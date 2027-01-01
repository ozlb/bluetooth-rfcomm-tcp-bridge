#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace bridge {
struct RelayOptions {
    std::size_t bufferBytes = 65536; // Maximum queued payload bytes in each direction.
    int stallTimeoutMs = 30000;     // Applies to pending writes/partial frames, not idle links.
    // A framed side carries four-byte headers and an explicit EOF frame over RFCOMM.
    bool leftFramed = false;
    bool rightFramed = false;
};
struct RelayResult {
    // Payload byte counts exclude framing headers.
    std::uint64_t leftToRight = 0;
    std::uint64_t rightToLeft = 0;
    std::string reason; // Human-readable reason the relay returned.
    bool clean = false; // True only when both stream directions drained through EOF.
};
// Relay both streams until EOF, an I/O failure, a stall, or a requested shutdown.
// Descriptors are borrowed: the caller remains responsible for closing them.
RelayResult relay(int left, int right, const std::atomic<bool>& stop,
                  const RelayOptions& options = {});
void nonblocking(int fd);
}
