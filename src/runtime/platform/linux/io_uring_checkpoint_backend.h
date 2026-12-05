#pragma once

#include "runtime/contract/checkpoint_io.h"

#include <memory>
#include <system_error>

namespace ninfer::io { class DurableDirectory; }

namespace ninfer::runtime {

struct IoUringCheckpointCapability {
    std::size_t memory_alignment = 0;
    std::size_t offset_alignment = 0;
    std::error_code error;
    [[nodiscard]] bool available() const noexcept { return memory_alignment != 0; }
};

// Probes the actual anchored filesystem and queue. No buffered or synchronous fallback.
[[nodiscard]] IoUringCheckpointCapability
probe_io_uring_checkpoint_capability(const io::DurableDirectory& root) noexcept;

[[nodiscard]] std::shared_ptr<ContinuationCheckpointReadQueue>
make_io_uring_checkpoint_read_queue(const io::DurableDirectory& root);

#if defined(NINFER_IO_URING_TESTING)
void io_uring_checkpoint_test_fail_next_submitted_batch() noexcept;
void io_uring_checkpoint_test_fail_next_handle_allocation() noexcept;
struct IoUringCheckpointTeardownEvidence {
    unsigned accepted = 0;
    unsigned retired = 0;
    unsigned pending_at_failure = 0;
    bool poisoned_buffer_unchanged = false;
};
[[nodiscard]] IoUringCheckpointTeardownEvidence io_uring_checkpoint_test_delayed_teardown(int borrowed_fd);
#endif

} // namespace ninfer::runtime
