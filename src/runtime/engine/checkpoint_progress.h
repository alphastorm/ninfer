#pragma once

#include <atomic>
#include <cstdint>

namespace ninfer::runtime {

// One raw context edge represents an entire Engine poll, not a frame submission.
// Attribute only a poll that starts with the coordinator's copy alone, retires
// that one operation, then reaches context idle. Compute events do not share this edge.
class CheckpointCopyPoll {
public:
    explicit CheckpointCopyPoll(bool only_copy) : candidate_(only_copy) {}
    bool candidate() const noexcept { return candidate_; }
    void before_poll(bool pending, bool only_copy) noexcept {
        candidate_ &= completed_ ? !pending : only_copy;
    }
    void context_event(bool published_maintenance, bool idle) noexcept {
        candidate_ &= !completed_ && published_maintenance && idle;
        completed_ = true;
    }
    bool sole_retirement() const noexcept { return candidate_ && completed_; }
private:
    bool candidate_, completed_ = false;
};

// Publish a single epoch: subtracting two independently sampled atomics could
// make an in-flight copy look like progress (or a regression) to a reader.
class CoordinatorEngineProgress {
public:
    void returned_lease() noexcept { ++epoch_; }
    void retired_context(const CheckpointCopyPoll& poll) noexcept {
        if (!poll.sole_retirement()) ++epoch_;
    }
    std::uint64_t load() const noexcept { return epoch_.load(); }
private:
    std::atomic<std::uint64_t> epoch_{0};
};
} // namespace ninfer::runtime
