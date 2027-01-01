#include "relay.hpp"
#include <algorithm>
#include <atomic>
#include <bluetooth/bluetooth.h>
#include <bluetooth/rfcomm.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
// The accept loop handles process signals; session workers observe this shared stop flag.
volatile std::sig_atomic_t interrupted = 0;
std::atomic<bool> stopping{false};
std::mutex logMutex;
void signalHandler(int) { interrupted = 1; }

// Keep output from concurrent session workers readable as one log line per event.
void log(const std::string& message) {
    std::lock_guard<std::mutex> guard(logMutex);
    std::cerr << message << std::endl;
}

// Capture errno immediately so the operation name and OS error stay together.
std::runtime_error error(const std::string& operation) {
    return std::runtime_error(operation + ": " + std::strerror(errno));
}

// Move-only descriptor owner. Accepted and connected sockets close on every exit path.
class Socket {
public:
    explicit Socket(int value = -1) : fd(value) {}
    ~Socket() { if (fd >= 0) close(fd); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd(other.release()) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) { if (fd >= 0) close(fd); fd = other.release(); }
        return *this;
    }
    int get() const { return fd; }
    int release() { int value = fd; fd = -1; return value; }
private:
    int fd;
};

// CLI settings shared by both roles. Only the endpoint relevant to a role is used.
struct Config {
    std::string role, peer, tcpHost = "127.0.0.1", listenHost = "127.0.0.1";
    int tcpPort = 9000, listenPort = 9001, channel = 4;
    int timeoutMs = 10000, maxSessions = 8, testLinkPort = 0;
    int security = BT_SECURITY_HIGH;
    bridge::RelayOptions relay;
};

// Parse a decimal option and reject trailing characters or values outside the CLI contract.
int number(const std::string& value, int minimum, int maximum) {
    std::size_t end = 0;
    int n = std::stoi(value, &end);
    if (end != value.size() || n < minimum || n > maximum)
        throw std::runtime_error("Numeric option out of range: " + value);
    return n;
}

// Validate and normalize a colon-separated Bluetooth controller address.
std::string mac(const std::string& text) {
    if (text.size() != 17 || strspn(text.c_str(), "0123456789abcdefABCDEF:") != 17)
        throw std::runtime_error("Expected a colon-separated Bluetooth MAC address");
    for (int i = 0; i < 17; ++i)
        if ((i % 3 == 2) != (text[i] == ':')) throw std::runtime_error("Invalid MAC format");
    bdaddr_t address{};
    if (str2ba(text.c_str(), &address) < 0) throw std::runtime_error("Invalid MAC");
    char normalized[18]{};
    ba2str(&address, normalized);
    return normalized;
}

// Parse the role and its name/value options before opening any sockets.
Config parse(int argc, char** argv) {
    if (argc < 2) throw std::runtime_error("Choose blue2lan or lan2blue; use --help");
    Config c;
    c.role = argv[1];
    if (c.role != "blue2lan" && c.role != "lan2blue") throw std::runtime_error("Unknown role");
    for (int i = 2; i < argc; ++i) {
        std::string key = argv[i];
        if (i + 1 >= argc) throw std::runtime_error("Missing value for " + key);
        std::string value = argv[++i];
        if (key == "--peer") c.peer = mac(value);
        else if (key == "--tcp-host") c.tcpHost = value;
        else if (key == "--tcp-port") c.tcpPort = number(value, 1, 65535);
        else if (key == "--listen-host") c.listenHost = value;
        else if (key == "--listen-port") c.listenPort = number(value, 1, 65535);
        else if (key == "--channel") c.channel = number(value, 1, 30);
        else if (key == "--connect-timeout-ms") c.timeoutMs = number(value, 100, 60000);
        else if (key == "--stall-timeout-ms") c.relay.stallTimeoutMs = number(value, 100, 600000);
        else if (key == "--buffer-bytes") c.relay.bufferBytes = number(value, 1024, 1048576);
        else if (key == "--max-sessions") c.maxSessions = number(value, 1, 64);
        else if (key == "--test-link-port") c.testLinkPort = number(value, 1024, 65535);
        else if (key == "--security" && (value == "high" || value == "medium"))
            c.security = value == "high" ? BT_SECURITY_HIGH : BT_SECURITY_MEDIUM;
        else throw std::runtime_error("Unknown option or value: " + key);
    }
    if (c.peer.empty() && !c.testLinkPort) throw std::runtime_error("--peer is required (explicit remote MAC / inbound allowlist)");
    // Validate numeric IPv4 without DNS lookups, including options unused by this role.
    in_addr address{};
    if (inet_pton(AF_INET, c.tcpHost.c_str(), &address) != 1 ||
        inet_pton(AF_INET, c.listenHost.c_str(), &address) != 1)
        throw std::runtime_error("TCP addresses must be numeric IPv4");
    return c;
}

// Create a close-on-exec nonblocking stream socket; TCP sockets also disable Nagle.
Socket create(int domain, int protocol) {
    Socket socket(::socket(domain, SOCK_STREAM | SOCK_CLOEXEC, protocol));
    if (socket.get() < 0) throw error("socket");
    bridge::nonblocking(socket.get());
    if (domain == AF_INET) {
        int on = 1;
        if (setsockopt(socket.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) < 0)
            throw error("TCP_NODELAY");
    }
    return socket;
}

// Build an IPv4 socket address after parse() has validated the numeric host string.
sockaddr_in tcpAddress(const std::string& host, int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &address.sin_addr);
    return address;
}

// Request the selected BlueZ security level on an RFCOMM socket.
void secure(int fd, int level) {
    bt_security security{};
    security.level = static_cast<std::uint8_t>(level);
    if (setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &security, sizeof(security)) < 0)
        throw error("setting Bluetooth security");
}

// Complete a nonblocking connect while enforcing one deadline for the attempt.
void connected(int fd, const sockaddr* address, socklen_t length, int timeoutMs) {
    if (::connect(fd, address, length) == 0) return;
    if (errno != EINPROGRESS && errno != EAGAIN) throw error("connect");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!stopping.load()) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) throw std::runtime_error("connect deadline expired");
        pollfd poller{fd, POLLOUT, 0};
        int n = poll(&poller, 1, static_cast<int>(std::min<long long>(remaining, 100)));
        if (n < 0) { if (errno == EINTR) continue; throw error("connect poll"); }
        if (!n) continue;
        int status = 0;
        socklen_t size = sizeof(status);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &status, &size) < 0) throw error("connect status");
        if (status) { errno = status; throw error("connect completion"); }
        return;
    }
    throw std::runtime_error("connect cancelled");
}

// Open the TCP destination. Test mode replaces only the radio hop with loopback TCP.
Socket tcpConnect(const Config& c, bool simulatedLink) {
    Socket socket = create(AF_INET, 0);
    auto address = tcpAddress(simulatedLink ? "127.0.0.1" : c.tcpHost,
                              simulatedLink ? c.testLinkPort : c.tcpPort);
    connected(socket.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address), c.timeoutMs);
    return socket;
}

// Connect to the configured Bluetooth controller and RFCOMM channel.
Socket bluetoothConnect(const Config& c) {
    Socket socket = create(AF_BLUETOOTH, BTPROTO_RFCOMM);
    secure(socket.get(), c.security);
    sockaddr_rc address{};
    address.rc_family = AF_BLUETOOTH;
    address.rc_channel = static_cast<std::uint8_t>(c.channel);
    str2ba(c.peer.c_str(), &address.rc_bdaddr);
    connected(socket.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address), c.timeoutMs);
    return socket;
}

// blue2lan listens on RFCOMM; lan2blue listens for local TCP clients.
Socket listener(const Config& c) {
    if (c.role == "lan2blue" || c.testLinkPort) {
        Socket socket = create(AF_INET, 0);
        int on = 1;
        if (setsockopt(socket.get(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) throw error("reuseaddr");
        auto address = tcpAddress(c.testLinkPort && c.role == "blue2lan" ? "127.0.0.1" : c.listenHost,
                                  c.role == "blue2lan" ? c.testLinkPort : c.listenPort);
        if (bind(socket.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) throw error("TCP bind");
        if (listen(socket.get(), c.maxSessions) < 0) throw error("TCP listen");
        return socket;
    }
    Socket socket = create(AF_BLUETOOTH, BTPROTO_RFCOMM);
    secure(socket.get(), c.security);
    sockaddr_rc address{};
    address.rc_family = AF_BLUETOOTH;
    address.rc_channel = static_cast<std::uint8_t>(c.channel);
    if (bind(socket.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) throw error("Bluetooth bind");
    if (listen(socket.get(), c.maxSessions) < 0) throw error("Bluetooth listen");
    return socket;
}

// The accept loop reclaims completed worker threads and joins active ones at shutdown.
struct Worker {
    std::thread thread;
    std::atomic<bool> done{false};
    ~Worker() { if (thread.joinable()) thread.join(); }
};

// Pair one accepted client with its destination, retrying setup before moving any bytes.
void session(Socket incoming, const Config& c, unsigned long id) {
    const std::string prefix = c.role + " session=" + std::to_string(id) + " ";
    try {
        Socket outgoing;
        for (int attempt = 1; attempt <= 3 && !stopping.load(); ++attempt) {
            try {
                outgoing = c.role == "blue2lan" ? tcpConnect(c, false)
                    : c.testLinkPort ? tcpConnect(c, true) : bluetoothConnect(c);
                break;
            } catch (const std::exception& e) {
                log(prefix + "connect attempt=" + std::to_string(attempt) + " failed: " + e.what());
                if (attempt == 3) throw;
                // Retry only before any application bytes have been forwarded.
                for (int tick = 0; tick < attempt * 10 && !stopping.load(); ++tick)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        if (stopping.load()) return;
        log(prefix + "connected");
        auto options = c.relay;
        options.leftFramed = c.role == "blue2lan";
        options.rightFramed = c.role == "lan2blue";
        auto result = bridge::relay(incoming.get(), outgoing.get(), stopping, options);
        log(prefix + "closed clean=" + (result.clean ? "true" : "false") +
            " forward=" + std::to_string(result.leftToRight) + " reverse=" +
            std::to_string(result.rightToLeft) + " reason=" + result.reason);
    } catch (const std::exception& e) { log(prefix + "closed error=" + e.what()); }
}
}

// Start the role-specific listener, enforce the inbound peer allowlist, and own sessions.
int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--help") {
        std::cout << "rfcomm-tcp-bridge {blue2lan|lan2blue} --peer AA:BB:CC:DD:EE:FF [options]\n"
            "blue2lan: Bluetooth listener -> --tcp-host 127.0.0.1 --tcp-port 9000\n"
            "lan2blue: --listen-host 127.0.0.1 --listen-port 9001 -> Bluetooth peer\n"
            "--channel 4 --security high|medium --connect-timeout-ms 10000\n"
            "--stall-timeout-ms 30000 --buffer-bytes 65536 --max-sessions 8\n"
            "--test-link-port PORT: replace ONLY Bluetooth with loopback TCP for tests\n";
        return 0;
    }
    std::vector<std::unique_ptr<Worker>> workers;
    try {
        Config config = parse(argc, argv);
        workers.reserve(static_cast<std::size_t>(config.maxSessions));
        std::signal(SIGINT, signalHandler);
        std::signal(SIGTERM, signalHandler);
        Socket server = listener(config);
        log(config.role + " listening; " + (config.testLinkPort ? "TEST LINK: loopback TCP, no Bluetooth" :
            "RFCOMM channel=" + std::to_string(config.channel) + " allowed-peer=" + config.peer));
        unsigned long nextId = 0;
        while (!interrupted) {
            // Reap finished sessions before accepting another connection.
            workers.erase(std::remove_if(workers.begin(), workers.end(),
                [](const auto& w) { return w->done.load(); }), workers.end());
            pollfd poller{server.get(), POLLIN, 0};
            int ready = poll(&poller, 1, 100);
            if (ready < 0) { if (errno == EINTR) continue; throw error("listener poll"); }
            if (!ready) continue;
            if (poller.revents & (POLLERR | POLLHUP | POLLNVAL)) throw std::runtime_error("listener unavailable");
            sockaddr_storage remote{};
            socklen_t size = sizeof(remote);
            Socket socket(accept4(server.get(), reinterpret_cast<sockaddr*>(&remote), &size,
                                  SOCK_NONBLOCK | SOCK_CLOEXEC));
            if (socket.get() < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                throw error("accept");
            }
            if (config.role == "lan2blue" || config.testLinkPort) {
                int on = 1;
                if (setsockopt(socket.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) < 0)
                    throw error("accepted TCP_NODELAY");
            }
            if (config.role == "blue2lan" && !config.testLinkPort) {
                // The main-side listener accepts only the configured Bluetooth peer.
                char peer[18]{};
                ba2str(&reinterpret_cast<sockaddr_rc*>(&remote)->rc_bdaddr, peer);
                if (config.peer != peer) { log("rejected unconfigured Bluetooth peer"); continue; }
            }
            if (workers.size() >= static_cast<std::size_t>(config.maxSessions)) {
                log("rejected connection: session limit");
                continue;
            }
            auto worker = std::make_unique<Worker>();
            Worker* current = worker.get();
            auto id = ++nextId;
            current->thread = std::thread([owned = std::move(socket), config, current, id]() mutable {
                session(std::move(owned), config, id);
                current->done.store(true);
            });
            workers.push_back(std::move(worker));
        }
        stopping.store(true);
        workers.clear();
        log(config.role + " stopped");
        return 0;
    } catch (const std::exception& e) {
        stopping.store(true);
        workers.clear();
        log(std::string("fatal: ") + e.what());
        return 1;
    }
}
