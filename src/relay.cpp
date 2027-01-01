#include "relay.hpp"
#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <vector>

namespace bridge {
using Clock = std::chrono::steady_clock;

// Relay owns no descriptors, so make both caller-provided sockets nonblocking in place.
void nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        throw std::runtime_error(std::string("fcntl: ") + std::strerror(errno));
}
namespace {
// These errors mean poll/recv/send can be retried without losing stream state.
bool transient() { return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK; }

// One bounded directional queue, plus independent framing and progress state.
struct Queue {
    explicit Queue(std::size_t size) : bytes(size) {}
    std::vector<char> bytes; // Fixed-capacity storage bounds queued application data.
    std::size_t begin = 0, end = 0; // Live payload occupies [begin, end).
    bool eof = false, shutdown = false; // Directional input EOF and delivered EOF state.
    std::array<char, 4> readHeader{}, writeHeader{}; // Partially read/written frame headers.
    std::size_t readHeaderBytes = 0, writeHeaderBytes = 0;
    std::size_t readRemaining = 0, writeRemaining = 0; // Payload bytes left in current frame.
    bool writeFrame = false; // A frame header has been prepared and is being sent.
    Clock::time_point progress = Clock::now(); // Last movement of queued output or EOF.
    Clock::time_point readProgress = Clock::now(); // Last byte of an unfinished input frame.
    std::size_t size() const { return end - begin; }
    void compact() {
        if (begin) {
            std::memmove(bytes.data(), bytes.data() + begin, size());
            end -= begin;
            begin = 0;
        }
    }
};
// Header high word: marker/version. Header low word: payload length or zero for EOF.
constexpr std::uint32_t frameMagic = 0xB7010000u; // Marker B7, version 1.
constexpr std::size_t maxFrameBytes = 16384;
// EOF remains pending until its TCP half-close or RFCOMM EOF frame is delivered.
bool pending(const Queue& q) { return q.size() || (q.eof && !q.shutdown); }
}

// Forward bytes bidirectionally with bounded queues and optional framing per endpoint.
// leftToRight uses the right socket as its destination; rightToLeft is the reverse.
RelayResult relay(int left, int right, const std::atomic<bool>& stop, const RelayOptions& options) {
    if (!options.bufferBytes || options.bufferBytes > 1024 * 1024 || options.stallTimeoutMs < 1)
        throw std::runtime_error("Invalid relay limits");
    nonblocking(left);
    nonblocking(right);
    Queue lr(options.bufferBytes), rl(options.bufferBytes);
    RelayResult result;
    while (!stop.load()) {
        Queue* queues[] = {&lr, &rl};
        // lr is read from left and written to right; rl is the reverse path.
        const int destinations[] = {right, left};
        const bool framedDestinations[] = {options.rightFramed, options.leftFramed};
        for (int i = 0; i < 2; ++i) {
            Queue& q = *queues[i];
            if (q.eof && !q.size() && !q.shutdown && !framedDestinations[i]) {
                // Drain before forwarding FIN; continue receiving the other direction.
                if (::shutdown(destinations[i], SHUT_WR) < 0 && errno != ENOTCONN) {
                    result.reason = std::string("shutdown: ") + std::strerror(errno);
                    return result;
                }
                q.shutdown = true;
            }
        }
        if (lr.shutdown && rl.shutdown) {
            result.clean = true;
            result.reason = "EOF drained";
            return result;
        }
        lr.compact(); rl.compact();
        // Poll only descriptors with work to do; a fully idle link should sleep here.
        pollfd fds[] = {{left, 0, 0}, {right, 0, 0}};
        if (!lr.eof && lr.end < lr.bytes.size()) fds[0].events |= POLLIN;
        if (!rl.eof && rl.end < rl.bytes.size()) fds[1].events |= POLLIN;
        if (pending(rl)) fds[0].events |= POLLOUT;
        if (pending(lr)) fds[1].events |= POLLOUT;
        // Avoid spinning on HUP for a descriptor that currently needs no I/O.
        for (auto& fd : fds) if (!fd.events) fd.fd = -1;
        int ready = poll(fds, 2, 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            result.reason = std::string("poll: ") + std::strerror(errno);
            return result;
        }
        for (int i = 0; i < 2; ++i) {
            if (fds[i].revents & (POLLERR | POLLNVAL)) {
                result.reason = "socket error/disconnection";
                return result;
            }
            Queue& output = i == 0 ? rl : lr;
            bool outputFramed = i == 0 ? options.leftFramed : options.rightFramed;
            if ((fds[i].revents & POLLOUT) && pending(output) && outputFramed) {
                if (!output.writeFrame) {
                    // Send at most one protocol-sized frame at a time from the queue.
                    output.writeRemaining = std::min(output.size(), maxFrameBytes);
                    std::uint32_t header = htonl(frameMagic | static_cast<std::uint32_t>(output.writeRemaining));
                    std::memcpy(output.writeHeader.data(), &header, 4);
                    output.writeHeaderBytes = 0;
                    output.writeFrame = true;
                }
                if (output.writeHeaderBytes < 4) {
                    ssize_t count = send(fds[i].fd, output.writeHeader.data() + output.writeHeaderBytes,
                                         4 - output.writeHeaderBytes, MSG_NOSIGNAL);
                    if (count > 0) {
                        output.writeHeaderBytes += static_cast<std::size_t>(count);
                        output.progress = Clock::now();
                    } else if (count == 0 || !transient()) {
                        result.reason = "framed header send failed";
                        return result;
                    }
                }
                if (output.writeHeaderBytes < 4) continue;
                if (!output.writeRemaining) {
                    // Versioned zero-length frame means directional EOF. Never
                    // shutdown(SHUT_WR) RFCOMM: Linux closes both directions.
                    output.shutdown = true;
                    output.writeFrame = false;
                }
            }
            if ((fds[i].revents & POLLOUT) && output.size() && !output.shutdown) {
                ssize_t count = send(fds[i].fd, output.bytes.data() + output.begin,
                                     outputFramed ? output.writeRemaining : output.size(), MSG_NOSIGNAL);
                if (count > 0) {
                    output.begin += static_cast<std::size_t>(count);
                    if (outputFramed) {
                        output.writeRemaining -= static_cast<std::size_t>(count);
                        if (!output.writeRemaining) output.writeFrame = false;
                    }
                    output.progress = Clock::now();
                    (i == 0 ? result.rightToLeft : result.leftToRight) += count;
                } else if (count == 0 || !transient()) {
                    result.reason = std::string("send: ") + (count == 0 ? "no progress" : std::strerror(errno));
                    return result;
                }
            }
            Queue& input = i == 0 ? lr : rl;
            bool inputFramed = i == 0 ? options.leftFramed : options.rightFramed;
            if ((fds[i].revents & (POLLIN | POLLHUP)) && !input.eof && input.end < input.bytes.size()) {
                bool empty = !input.size();
                if (inputFramed && !input.readRemaining) {
                    // Read a complete header before accepting any framed payload bytes.
                    ssize_t count = recv(fds[i].fd, input.readHeader.data() + input.readHeaderBytes,
                                         4 - input.readHeaderBytes, 0);
                    if (count > 0) {
                        input.readHeaderBytes += static_cast<std::size_t>(count);
                        input.readProgress = Clock::now();
                    }
                    else if (count == 0 || !transient()) {
                        result.reason = "framed link ended without EOF frame";
                        return result;
                    }
                    if (input.readHeaderBytes < 4) continue;
                    std::uint32_t header = 0;
                    std::memcpy(&header, input.readHeader.data(), 4);
                    header = ntohl(header);
                    input.readHeaderBytes = 0;
                    input.readRemaining = header & 0xFFFFu;
                    if ((header & 0xFFFF0000u) != frameMagic || input.readRemaining > maxFrameBytes) {
                        result.reason = "invalid Bluetooth bridge frame/version/length";
                        return result;
                    }
                    if (!input.readRemaining) {
                        // A zero-size frame conveys EOF without RFCOMM shutdown semantics.
                        input.eof = true;
                        if (empty) input.progress = Clock::now();
                        continue;
                    }
                }
                ssize_t count = recv(fds[i].fd, input.bytes.data() + input.end,
                                     inputFramed ? std::min(input.readRemaining, input.bytes.size() - input.end)
                                                 : input.bytes.size() - input.end, 0);
                if (count > 0) {
                    input.end += static_cast<std::size_t>(count);
                    if (inputFramed) input.readRemaining -= static_cast<std::size_t>(count);
                    input.readProgress = Clock::now();
                    if (empty) input.progress = Clock::now();
                } else if (count == 0) {
                    if (inputFramed) { result.reason = "truncated Bluetooth bridge frame"; return result; }
                    input.eof = true;
                    if (empty) input.progress = Clock::now();
                }
                else if (!transient()) {
                    result.reason = std::string("recv: ") + std::strerror(errno);
                    return result;
                }
            }
        }
        auto now = Clock::now();
        for (Queue* q : queues) {
            // Do not time out an idle open connection; only unfinished work can stall.
            if (pending(*q) && std::chrono::duration_cast<std::chrono::milliseconds>(now - q->progress).count() >= options.stallTimeoutMs) {
                result.reason = "pending write stalled";
                return result;
            }
            if ((q->readRemaining || q->readHeaderBytes) && q->size() < q->bytes.size() &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - q->readProgress).count() >= options.stallTimeoutMs) {
                result.reason = "partial Bluetooth bridge frame stalled";
                return result;
            }
        }
    }
    result.reason = "stopping";
    return result;
}
}
