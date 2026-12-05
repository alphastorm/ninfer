#pragma once

#include "runtime/contract/durable_engine_api.h"

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace ninfer::serve {

inline constexpr unsigned kCheckpointRetryRearms = 6;
inline constexpr std::chrono::milliseconds kCheckpointRetryFallback{1000};
inline constexpr std::chrono::milliseconds kBusyPressureRetrySpacing{100};
inline constexpr std::chrono::milliseconds kPressureRetryWindow{10'000};

// Readers can outlive the service. The store owns this wake source, not a callback
// into the coordinator. Its lock orders the last-pin event against the queue's wait.
struct CheckpointQueueSignal {
    std::mutex mutex;
    std::condition_variable changed;
    std::uint64_t pin_releases = 0;
};

enum class CheckpointProgressSource : std::uint8_t { None, EngineOrStorage, Storage, EngineOrPublication, Publication };

[[nodiscard]] constexpr CheckpointProgressSource checkpoint_retry_progress(
    runtime::DurableReason reason, bool awaiting_publication) noexcept {
    using Reason = runtime::DurableReason;
    using Source = CheckpointProgressSource;
    if (awaiting_publication) return Source::Publication;
    switch (reason) {
    case Reason::IoUnavailable: return Source::Storage;
    case Reason::Capacity: return Source::EngineOrStorage;
    case Reason::TransactionBusy:
    case Reason::TagMismatch:
    case Reason::StalePublication:
    case Reason::StaleRevision: return Source::EngineOrPublication;
    default: return Source::None;
    }
}

[[nodiscard]] constexpr bool checkpoint_worth_saving(std::uint64_t frontier_tokens,
                                                     std::uint64_t minimum_tokens,
                                                     bool generation_on_disk) noexcept {
    return frontier_tokens >= minimum_tokens || generation_on_disk;
}

} // namespace ninfer::serve
