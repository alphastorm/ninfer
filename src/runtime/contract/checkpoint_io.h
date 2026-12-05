#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace ninfer::runtime {

struct ContinuationCheckpointReadRequest {
    std::uint64_t file_offset = 0;
    std::span<std::byte> destination;
};

class ContinuationCheckpointReadCompletion {
public:
    virtual ~ContinuationCheckpointReadCompletion() = default;
    // Errors may be reported only after all destination writers have retired.
    virtual void wait() = 0;
};

class ContinuationCheckpointReadQueue {
public:
    virtual ~ContinuationCheckpointReadQueue() = default;
    [[nodiscard]] virtual std::string_view backend_name() const noexcept = 0;
    [[nodiscard]] virtual bool available() const noexcept = 0;
    // Borrow an already anchored fd. Both its file and the destination must survive until
    // completion; destroying the returned handle also joins any accepted work.
    [[nodiscard]] virtual std::unique_ptr<ContinuationCheckpointReadCompletion>
    submit(int fd, std::span<const ContinuationCheckpointReadRequest> requests) = 0;
};

// Rejects empty, overflowing or out-of-file requests before making any destination visible.
void validate_checkpoint_reads(std::uint64_t file_bytes,
                               std::span<const ContinuationCheckpointReadRequest> requests);

} // namespace ninfer::runtime
