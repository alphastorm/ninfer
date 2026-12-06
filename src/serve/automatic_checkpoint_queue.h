#pragma once

#include "serve/checkpoint_policy.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace ninfer::serve {

struct CheckpointSaveProgress {
    std::uint64_t engine = 0;
    std::uint64_t publication = 0;
    std::uint64_t storage = 0;
};
enum class CheckpointQueueWake { ProducerAnswer, SlotAvailable };

enum class PressureAbandonLimit : std::uint8_t { Budget, Window, DeferralRefused };
[[nodiscard]] constexpr std::string_view pressure_abandon_limit_name(PressureAbandonLimit limit) noexcept {
    switch (limit) {
    case PressureAbandonLimit::Budget: return "budget";
    case PressureAbandonLimit::Window: return "window";
    case PressureAbandonLimit::DeferralRefused: return "deferral_refused";
    }
    std::terminate();
}

struct PressureAbandonment {
    runtime::DurableReason reason;
    PressureAbandonLimit limit;
    unsigned attempts;
    std::uint64_t elapsed_ms;
    std::uint64_t total;
};

struct AutomaticCheckpointResult {
    std::string tag;
    runtime::DurableReason reason = runtime::DurableReason::IoUnavailable;
    bool awaiting_publication = false;
    bool pinned_capacity = false;
    bool pinned_quota = false;
    bool returned_lease = false;
};

// One bounded asynchronous coordinator. The worker consults only in-memory answers;
// saves and pre-settlement receipts always run on the coordinator thread.
class AutomaticCheckpointQueue final : public runtime::PressureCheckpointHandler {
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;
    using Save = std::function<AutomaticCheckpointResult(
        std::string_view session, std::optional<std::string_view> tag)>;
    // Read-only counters and clock; these providers must not throw or enter Engine/Responses.
    using Progress = std::function<CheckpointSaveProgress()>;
    using Abandoned = std::function<bool(const PressureAbandonment&)>;

    AutomaticCheckpointQueue(CheckpointQueueSignal&, Save, Progress, std::function<void(CheckpointQueueWake)>, Abandoned,
                             Now now = Clock::now);
    ~AutomaticCheckpointQueue() override;
    [[nodiscard]] bool stopping() const noexcept { return stopping_.load(); }
    // request_stop sets the latch under this same lock. Hold only for the RAM
    // insertion, never for a socket probe, native settlement or notification.
    [[nodiscard]] std::unique_lock<std::mutex> guard_response_insert() const {
        std::unique_lock lock(signal_.mutex);
        if (stopping()) return {};
        return lock;
    }
    [[nodiscard]] bool allows_pressure_loss() const noexcept override { return !stopping(); }
    void completed_turn(std::string_view session, std::string_view tag, std::uint64_t order, bool worthwhile) noexcept;
    void save_before_eviction(std::span<runtime::PressureCheckpointVictim>) noexcept override;
    runtime::PressureCheckpointOutcome invalidate_saved(std::string_view session, std::string_view tag) noexcept override;
    void published(std::string_view session, std::string_view tag) noexcept;
    // Wake only. Callers publish the actual progress counter before invoking this method.
    void progress_changed() noexcept;
    void request_stop() noexcept;
    void drain() noexcept;

private:
    class Lock;
    enum class Phase { Ready, Running, Deferred, PinBlocked, Exhausted, RecordLoss, Settled };
    struct Entry {
        std::string tag;
        std::uint64_t revision = 0;
        // Rejects delayed completion notifications, never native consultations.
        std::uint64_t notification_floor = 0;
        std::optional<runtime::PressureEndpoint> endpoint;
        Phase phase = Phase::Ready;
        runtime::DurableReason reason = runtime::DurableReason::None;
        unsigned attempts = 0;
        unsigned rearms = 0;
        unsigned automatic_busy_rearms = 0;
        bool pressure = false;
        bool busy = false;
        bool abandoned = false;
        bool receipt_spent = false;
        bool final_retry_used = false;
        bool recovery_probe = false;
        CheckpointProgressSource progress = CheckpointProgressSource::None;
        CheckpointSaveProgress observed;
        std::uint64_t observed_releases = 0;
        Clock::time_point refused_at{};
        Clock::time_point pressed_at{};
        std::optional<Clock::time_point> window_from;
        PressureAbandonLimit loss_limit = PressureAbandonLimit::Budget;
        bool retired() const noexcept { return endpoint && endpoint->lifetime.expired(); }
        bool idle() const noexcept { return phase == Phase::Settled || phase == Phase::Exhausted; }
        bool rearm_if_signalled(CheckpointSaveProgress, std::uint64_t pin_releases) noexcept;
        bool retry_at_limit(CheckpointSaveProgress) noexcept;
    };
    using Table = std::map<std::string, Entry, std::less<>>;
    Entry* lookup(std::string_view);
    bool activate(std::string_view);
    void park(std::string_view);
    void observe_slots();
    [[nodiscard]] bool make_room();
    void run();

    Save save_;
    Progress progress_;
    std::function<void(CheckpointQueueWake)> notify_engine_;
    Abandoned abandoned_;
    Now now_;
    CheckpointQueueSignal& signal_;
    // Producer slots include a disposable cache of unwitnessed idle answers. Native
    // answers (and the spent-turn veto) outlive their slot, never their weak owner.
    Table entries_, parked_;
    static constexpr std::size_t slot_limit = 64;
    bool full_ = false;
    unsigned slot_wakes_ = 0;
    std::uint64_t next_revision_ = 1;
    std::uint64_t abandoned_total_ = 0;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

} // namespace ninfer::serve
