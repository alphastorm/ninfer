#include "fixtures/durable/posix_test.h"
#include "serve/automatic_checkpoint_queue.h"

#include <atomic>
#include <condition_variable>
#include <map>

using namespace durable_test;
using namespace ninfer::serve;
using namespace std::chrono_literals;
using Reason = ninfer::runtime::DurableReason;
using Outcome = ninfer::runtime::PressureCheckpointOutcome;
using Victim = ninfer::runtime::PressureCheckpointVictim;

namespace {
class Scenario {
public:
    using Save = std::function<AutomaticCheckpointResult(std::string_view, unsigned)>;
    explicit Scenario(Save save, bool block_loss = false)
        : block_loss_(block_loss), queue(signal_,
            [&, save = std::move(save)](auto session, auto tag) {
                unsigned ordinal;
                {
                    std::lock_guard lock(mutex_);
                    ordinal = ++calls_[std::string(session)];
                    seen_.notify_all();
                }
                if (session.starts_with("fence-")) return AutomaticCheckpointResult{std::string(*tag), Reason::None};
                return save(session, ordinal);
            },
            [&] { return CheckpointSaveProgress{engine.load(), publication.load(), storage.load()}; },
            [&] { std::lock_guard lock(mutex_); ++wakeups; seen_.notify_all(); },
            [&](const auto& receipt) {
                std::unique_lock lock(mutex_);
                losses_.push_back(receipt);
                seen_.notify_all();
                seen_.wait(lock, [&] { return !block_loss_; });
            },
            [&] { return base_ + std::chrono::milliseconds(ticks_.load()); }) {}

    ~Scenario() { release_loss(); }

    void fence() {
        const auto key = "fence-" + std::to_string(++fences_);
        queue.completed_turn(key, "tag", true);
        await([&] { return calls_.contains(key); });
    }
    void advance(unsigned ms) {
        ticks_ += ms;
        queue.progress_changed();
    }
    unsigned calls(std::string key) {
        std::lock_guard lock(mutex_);
        return calls_[std::move(key)];
    }
    Victim ask(std::string_view session, std::string_view tag = "tag") {
        Victim victim{session, tag};
        queue.save_before_eviction(std::span(&victim, 1));
        return victim;
    }
    PressureAbandonment abandonment() {
        await([&] { return !losses_.empty(); });
        std::lock_guard lock(mutex_);
        return losses_.back();
    }
    void release_loss() {
        std::lock_guard lock(mutex_);
        block_loss_ = false;
        seen_.notify_all();
    }
    void await_wakes(unsigned count) { await([&] { return wakeups >= count; }); }
    unsigned wakes() {
        std::lock_guard lock(mutex_);
        return wakeups;
    }

    std::atomic<std::uint64_t> engine{0}, publication{0}, storage{0};

private:
    void await(const std::function<bool()>& predicate) {
        std::unique_lock lock(mutex_);
        check(seen_.wait_for(lock, 1500ms, predicate), "checkpoint coordinator did not reach the driven barrier");
    }
    const AutomaticCheckpointQueue::Clock::time_point base_ = AutomaticCheckpointQueue::Clock::now();
    std::atomic<unsigned> ticks_{0};
    std::mutex mutex_;
    std::condition_variable seen_;
    std::map<std::string, unsigned> calls_;
    std::vector<PressureAbandonment> losses_;
    unsigned fences_ = 0, wakeups = 0;
    bool block_loss_;
    CheckpointQueueSignal signal_;

public:
    AutomaticCheckpointQueue queue;
};

void retry_sources() {
    Scenario scenario([](auto key, unsigned attempt) {
        if (attempt > 1) return AutomaticCheckpointResult{"tag", Reason::None};
        if (key == "disk") return AutomaticCheckpointResult{"tag", Reason::IoUnavailable};
        if (key == "quota") return AutomaticCheckpointResult{"tag", Reason::Quota};
        if (key.starts_with("capacity")) return AutomaticCheckpointResult{"tag", Reason::Capacity};
        return AutomaticCheckpointResult{"tag", Reason::TransactionBusy, true};
    });
    (void)scenario.ask("disk");
    (void)scenario.ask("quota");
    (void)scenario.ask("capacity-disk");
    (void)scenario.ask("http");
    scenario.fence();
    for (unsigned i = 0; i != 3; ++i) scenario.queue.progress_changed();
    scenario.fence();
    check(scenario.calls("disk") == 1 && scenario.calls("quota") == 1 &&
          scenario.calls("capacity-disk") == 1 && scenario.calls("http") == 1,
          "wake without progress rearmed a refusal");
    ++scenario.storage;
    scenario.advance(0);
    scenario.fence();
    check(scenario.calls("disk") == 2 && scenario.ask("quota").reason == Reason::None &&
          scenario.ask("quota").outcome == Outcome::Settled && scenario.calls("capacity-disk") == 2 &&
          scenario.calls("http") == 1, "storage progress did not rearm the storage refusals");
    (void)scenario.ask("capacity-engine");
    scenario.fence();
    ++scenario.engine;
    scenario.advance(0);
    scenario.fence();
    check(scenario.calls("capacity-engine") == 2 && scenario.calls("http") == 1,
          "admission progress rearmed an HTTP publication wait");
    scenario.advance(20'000);
    scenario.fence();
    check(scenario.calls("http") == 1, "publication wait retried on a timer");
    ++scenario.publication;
    scenario.advance(0);
    scenario.fence();
    check(scenario.ask("http").outcome == Outcome::Settled, "HTTP publication progress did not rearm its own wait");
}

void bounded_pressure() {
    Scenario scenario([](auto key, unsigned attempt) {
        if (key == "saved") return AutomaticCheckpointResult{"tag", Reason::None};
        return AutomaticCheckpointResult{"tag", Reason::Capacity, false, attempt == 3};
    }, true);
    std::array<Victim, 2> plan{{{"saved", "tag"}, {"loss", "tag"}}};
    scenario.queue.save_before_eviction(plan);
    scenario.fence();
    scenario.queue.save_before_eviction(plan);
    check(plan[0].outcome == Outcome::Settled && plan[1].outcome == Outcome::Pending,
          "partial pressure plan did not carry saved/pending separately");
    scenario.advance(1000);
    scenario.fence();
    scenario.advance(1000);
    scenario.fence(); // Third attempt is a busy capacity refusal; clear the persistent window.
    ++scenario.engine;
    scenario.advance(99);
    scenario.fence();
    check(scenario.calls("loss") == 3, "pinned capacity spun before 100 ms");
    scenario.advance(1);
    scenario.fence();
    check(scenario.calls("loss") == 4 && scenario.ask("saved").outcome == Outcome::Settled,
          "busy progress refused rearm or a pending peer consumed the saved answer");
    for (unsigned i = 0; i < 3; ++i) {
        scenario.advance(1000);
        scenario.fence();
    }
    scenario.advance(1000);
    const auto receipt = scenario.abandonment();
    check(receipt.reason == Reason::Capacity && receipt.limit == PressureAbandonLimit::Budget &&
          receipt.attempts == 8 && receipt.total == 1, "busy reset a spent retry budget or spent it itself");
    check(scenario.ask("loss").outcome == Outcome::Pending, "abandonment was visible before its receipt returned");
    scenario.release_loss();
    scenario.fence();
    check(scenario.ask("loss").reason == Reason::Capacity && scenario.ask("loss").outcome == Outcome::Abandoned,
          "exhausted retry budget did not authorize receipted abandonment");
    scenario.queue.invalidate_saved("saved", "wrong");
    scenario.fence();
    check(scenario.calls("saved") == 1, "wrong victim invalidated unrelated coverage");
    scenario.queue.invalidate_saved("saved", "tag");
    scenario.fence();
    check(scenario.calls("saved") == 2, "stale proof left a permanent saved answer");
    scenario.queue.drain();
    check(scenario.ask("loss").outcome == Outcome::Pending &&
          scenario.ask("saved").outcome == Outcome::Settled, "drain exposed unsaved pressure loss as permission");
}

void window_and_full_table() {
    Scenario window([](auto, unsigned) { return AutomaticCheckpointResult{"tag", Reason::IoUnavailable}; });
    (void)window.ask("loss");
    window.fence();
    check(window.ask("loss").outcome == Outcome::Pending, "transient storage refusal authorized release");
    window.advance(10'000);
    const auto abandoned = window.abandonment();
    window.fence();
    check(abandoned.limit == PressureAbandonLimit::Window && abandoned.attempts == 1,
          "consecutive refusal window did not terminate without further saves");
    const auto answer = window.ask("loss");
    check(answer.outcome == Outcome::Abandoned && answer.reason == Reason::IoUnavailable,
          "exhausted storage window was indistinguishable from a transient refusal");
    window.queue.drain();

    Scenario full([](auto, unsigned) { return AutomaticCheckpointResult{"tag", Reason::TransactionBusy, true}; });
    std::vector<std::string> names;
    for (unsigned i = 0; i < 65; ++i) names.push_back(std::to_string(i));
    std::vector<Victim> all;
    for (const auto& name : names) all.push_back({name, "tag"});
    full.queue.save_before_eviction(all);
    for (const auto& entry : all) check(entry.outcome == Outcome::Pending, "unadmitted victim authorized release");
    // Populate settled work at the same bound independently; a completed slot must not
    // permanently refuse the next victim after pressure has gone away.
    Scenario settled([](auto, unsigned) { return AutomaticCheckpointResult{"tag", Reason::None}; });
    for (const auto& name : names) {
        const auto wakes = settled.wakes();
        (void)settled.ask(name);
        settled.await_wakes(wakes + 1);
    }
    check(settled.ask(names.back()).outcome == Outcome::Settled,
          "full coordinator did not prune a settled entry without outstanding work");
}

void promoted_busy_saves_retry_under_pressure() {
    for (auto busy : {Reason::TransactionBusy, Reason::Capacity}) {
        for (bool persistent_at_exhaustion : {false, true}) {
            const unsigned automatic_attempts = 1 + kCheckpointRetryRearms;
            const unsigned first_persistent = automatic_attempts + !persistent_at_exhaustion;
            const unsigned recovers_at = first_persistent + kCheckpointRetryRearms;
            Scenario scenario([&](auto, unsigned attempt) {
                if (attempt < first_persistent)
                    return AutomaticCheckpointResult{"tag", busy, false, busy == Reason::Capacity};
                if (attempt < recovers_at)
                    return AutomaticCheckpointResult{"tag", Reason::IoUnavailable};
                return AutomaticCheckpointResult{"tag", Reason::None};
            });
            scenario.queue.completed_turn("owner", "tag", true);
            scenario.fence();
            for (unsigned i = 0; i < kCheckpointRetryRearms; ++i) {
                scenario.advance(1000);
                scenario.fence();
            }
            scenario.advance(20'000);
            scenario.fence();
            check(scenario.calls("owner") == automatic_attempts, "automatic saves did not stop");
            check(scenario.ask("owner").outcome == Outcome::Pending, "promotion licensed immediate loss");
            scenario.fence();
            for (auto attempt = automatic_attempts + 1; attempt < recovers_at; ++attempt) {
                check(scenario.ask("owner").outcome == Outcome::Pending, "busy retry spent the loss budget");
                scenario.advance(1000);
                scenario.fence();
            }
            const auto saved = scenario.ask("owner");
            check(saved.outcome == Outcome::Settled && saved.reason == Reason::None,
                  "automatic busy exhaustion prevented the promoted save from recovering");
        }
    }
}

void stop_during_loss_receipt() {
    Scenario scenario([](auto key, unsigned) {
        return AutomaticCheckpointResult{"tag",
            key == "terminal" ? Reason::RequiredResponseMissing : Reason::IoUnavailable};
    }, true);
    (void)scenario.ask("terminal");
    (void)scenario.ask("loss");
    scenario.fence();
    check(scenario.ask("terminal").outcome == Outcome::Settled, "terminal victim did not settle before Stop");
    scenario.advance(10'000);
    check(scenario.abandonment().reason == Reason::IoUnavailable, "loss receipt did not enter its barrier");
    std::thread draining([&] { scenario.queue.drain(); });
    // A retained terminal answer becomes Pending as soon as Stop has latched, while the
    // blocked callback keeps the drain from returning. No sleep orders the two threads.
    const auto deadline = AutomaticCheckpointQueue::Clock::now() + 1500ms;
    while (scenario.ask("terminal").outcome == Outcome::Settled &&
           AutomaticCheckpointQueue::Clock::now() < deadline) std::this_thread::yield();
    const bool stopped = scenario.ask("terminal").outcome == Outcome::Pending;
    scenario.release_loss();
    draining.join();
    check(stopped && scenario.ask("loss").outcome == Outcome::Pending,
          "Stop exposed asynchronously abandoned loss instead of deferring to final save");
}
} // namespace

int main() {
    return run([] {
        retry_sources(); bounded_pressure(); promoted_busy_saves_retry_under_pressure();
        window_and_full_table(); stop_during_loss_receipt();
    });
}
