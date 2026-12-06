#include "fixtures/durable/posix_test.h"
#include "runtime/engine/checkpoint_progress.h"
#include "serve/automatic_checkpoint_queue.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <semaphore>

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
    explicit Scenario(Save save, bool block_loss = false,
                      const ninfer::runtime::CoordinatorEngineProgress* native = nullptr)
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
            [&, native] { return CheckpointSaveProgress{native ? native->load() : engine.load(),
                                                        publication.load(), storage.load()}; },
            [&](CheckpointQueueWake) { std::lock_guard lock(mutex_); ++wakeups; seen_.notify_all(); },
            [&](const auto& receipt) {
                std::unique_lock lock(mutex_);
                losses_.push_back(receipt);
                seen_.notify_all();
                seen_.wait(lock, [&] { return !block_loss_; });
                return true;
            },
            [&] { return base_ + std::chrono::milliseconds(ticks_.load()); }) {}

    ~Scenario() { release_loss(); }

    void fence() {
        const auto key = "fence-" + std::to_string(++fences_);
        queue.completed_turn(key, "tag", 1, true);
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
    ninfer::runtime::PressureEndpoint witness(std::string_view session) {
        auto& turn = owners_[std::string(session)];
        if (!turn) turn = std::make_shared<std::atomic<std::uint64_t>>(1);
        return {1, turn};
    }
    Victim ask(std::string_view session, std::string_view tag = "tag",
               std::optional<ninfer::runtime::PressureEndpoint> endpoint = {}) {
        if (!endpoint && tag == "tag") endpoint = witness(session);
        Victim victim{.session_sha256 = session, .checkpoint_tag = tag, .endpoint = std::move(endpoint)};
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
    std::size_t receipts() {
        std::lock_guard lock(mutex_);
        return losses_.size();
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
    std::map<std::string, std::shared_ptr<std::atomic<std::uint64_t>>> owners_;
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
    plan[1].endpoint = scenario.witness("loss");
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
    check(scenario.ask("loss").reason == Reason::Cancelled &&
          scenario.ask("saved").reason == Reason::Cancelled, "drain exposed stale pressure permission");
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
    const auto empty = full.ask("unknown", "");
    check(empty.outcome == Outcome::Settled && empty.reason == Reason::EmptyTag,
          "empty pressure tag claimed a pending producer");
    std::vector<std::string> names;
    for (unsigned i = 0; i < 65; ++i) names.push_back(std::to_string(i));
    std::vector<Victim> all;
    for (const auto& name : names) all.push_back({name, "tag"});
    full.queue.save_before_eviction(all);
    for (unsigned i = 0; i + 1 < all.size(); ++i)
        check(all[i].outcome == Outcome::Pending, "admitted victim settled without a save");
    check(all.back().outcome == Outcome::Settled && all.back().reason == Reason::Capacity,
          "unadmitted victim claimed a pending save");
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
            scenario.queue.completed_turn("owner", "tag", 1, true);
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
    // A retained terminal answer becomes Cancelled as soon as Stop has latched, while the
    // blocked callback keeps the drain from returning. No sleep orders the two threads.
    const auto deadline = AutomaticCheckpointQueue::Clock::now() + 1500ms;
    while (scenario.ask("terminal").reason != Reason::Cancelled &&
           AutomaticCheckpointQueue::Clock::now() < deadline) std::this_thread::yield();
    const bool stopped = scenario.ask("terminal").reason == Reason::Cancelled;
    scenario.release_loss();
    draining.join();
    check(stopped && scenario.ask("loss").reason == Reason::Cancelled,
          "Stop exposed asynchronously abandoned loss instead of deferring to final save");
}

void recovery_at_loss_boundary() {
    std::binary_semaphore held{0}, resume{0};
    Scenario promoted([&](auto key, unsigned attempt) {
        if (key == "gate") {
            held.release();
            resume.acquire();
            return AutomaticCheckpointResult{"tag", Reason::None};
        }
        return AutomaticCheckpointResult{"tag", attempt <= 1 + kCheckpointRetryRearms ? Reason::Capacity : Reason::None};
    });
    promoted.queue.completed_turn("owner", "tag", 1, true);
    promoted.fence();
    for (unsigned i = 0; i < kCheckpointRetryRearms; ++i) {
        promoted.advance(1000);
        promoted.fence();
    }
    (void)promoted.ask("gate");
    check(held.try_acquire_for(1500ms), "coordinator did not enter its gate");
    ++promoted.storage;
    const auto first = promoted.ask("owner"); // verifier sees storage before the coordinator
    resume.release();
    check(first.outcome == Outcome::Pending, "promotion consumed a pending storage retry");
    promoted.fence();
    check(promoted.ask("owner").outcome == Outcome::Settled && promoted.ask("owner").reason == Reason::None,
          "exhausted capacity abandoned a feasible save");

    for (bool during_receipt : {false, true}) {
        for (bool feasible : {false, true}) {
            Scenario window([=](auto, unsigned attempt) {
                return AutomaticCheckpointResult{"tag", feasible && attempt > 1 ? Reason::None : Reason::IoUnavailable};
            }, during_receipt);
            (void)window.ask("owner");
            window.fence();
            if (!during_receipt) ++window.storage;
            window.advance(10'000);
            if (during_receipt) {
                (void)window.abandonment();
                ++window.storage;
                window.release_loss();
            }
            window.fence();
            const auto v = window.ask("owner");
            check(window.calls("owner") == 2 && window.receipts() == (during_receipt || !feasible) &&
                  v.outcome == (!feasible && !during_receipt ? Outcome::Abandoned : Outcome::Settled) &&
                  v.reason == (feasible ? Reason::None : Reason::IoUnavailable),
                  "limit ignored progress, reset spent budget or reused a withdrawn receipt");
        }
    }

    // A matching counter may advance during *every* save. Consumption of an
    // in-flight signal cannot mean either unbounded retries or permission to lose.
    Scenario churn([&](auto, unsigned) {
        ++churn.engine;
        return AutomaticCheckpointResult{"tag", Reason::Capacity};
    });
    (void)churn.ask("owner");
    churn.fence();
    const auto refusal = churn.ask("owner");
    check(churn.calls("owner") == 2 + kCheckpointRetryRearms &&
          refusal.outcome == Outcome::Settled && refusal.reason == Reason::Capacity,
          "progress throughout exhaustion did not terminate with the native endpoint protected");
}

void receipt_belongs_to_turn() {
    Scenario s([](auto key, unsigned) {
        return key == "owner" ? AutomaticCheckpointResult{"", Reason::IoUnavailable}
                              : AutomaticCheckpointResult{"", Reason::TransactionBusy, true};
    });
    auto endpoint = std::make_shared<std::atomic<std::uint64_t>>(1);
    (void)s.ask("owner", "tag", ninfer::runtime::PressureEndpoint{1, endpoint});
    s.fence();
    s.await_wakes(1); // the fence has settled, so the slot can be pruned below
    s.advance(kPressureRetryWindow.count());
    (void)s.abandonment();
    s.await_wakes(2); // receipted settlement
    s.queue.published("owner", "tag");
    s.queue.completed_turn("owner", "tag", 1, true); // duplicate notification, not a new turn
    s.queue.completed_turn("owner", "not-promoted", 2, false);
    const auto ask_owner = [&] { return s.ask("owner", "tag", ninfer::runtime::PressureEndpoint{1, endpoint}); };
    check(ask_owner().outcome == Outcome::Settled && ask_owner().reason == Reason::None &&
          s.ask("owner", "stale-plan").reason == Reason::TagMismatch, "a consultation replaced a receipted turn");
    for (unsigned i = 0; i < 63; ++i)
        check(s.ask(std::to_string(i)).outcome == Outcome::Pending, "could not fill queue beside receipt");
    const auto wakes = s.wakes();
    s.queue.invalidate_saved("owner", "tag");
    s.await_wakes(wakes + 1);
    check(ask_owner().outcome == Outcome::Settled && ask_owner().reason == Reason::IoUnavailable &&
          s.receipts() == 1, "lost the spent receipt at the table bound");
    check(s.ask("overflow").outcome == Outcome::Pending, "settled live turn retained its producer slot");
    endpoint.reset();
    s.queue.completed_turn("owner", "next", 3, false);
    check(s.ask("overflow").outcome == Outcome::Pending, "fresh response did not retire the old turn's receipt");
}

void full_volume_peers(bool one_host_slot) {
    std::atomic<bool> older_busy{!one_host_slot};
    char host_owner = 0;
    ninfer::runtime::CoordinatorEngineProgress native;
    Scenario s([&](auto key, unsigned) {
        if (key == "a" && older_busy) return AutomaticCheckpointResult{"tag", Reason::TransactionBusy};
        // A single Host slot can retain either victim's redundant replica, not both.
        // Switching owners then retires a Host copy before the failing write returns its lease.
        const bool copied = one_host_slot && std::exchange(host_owner, key.front()) != key.front();
        if (copied) {
            ninfer::runtime::CheckpointCopyPoll copy(true);
            copy.before_poll(true, true);
            copy.context_event(true, true);
            copy.before_poll(false, false);
            native.retired_context(copy);
        }
        native.returned_lease();
        return AutomaticCheckpointResult{.tag = "tag", .reason = Reason::Capacity, .returned_lease = true};
    }, false, &native);
    const auto exhaust = [&] {
        s.fence();
        for (unsigned i = 0; i <= kCheckpointRetryRearms; ++i) {
            s.advance(kCheckpointRetryFallback.count());
            s.fence();
        }
    };
    s.queue.completed_turn("a", "tag", 1, true);
    if (one_host_slot) {
        exhaust();
        s.queue.completed_turn("b", "tag", 1, true);
        s.fence(); // b has taken a's Host slot; a is the oldest exhausted entry.
        (void)s.ask("a");
        s.fence(); // no peer can overtake a between its final retry and its decision
        const auto a = s.ask("a");
        check(a.outcome == Outcome::Abandoned && a.reason == Reason::Capacity && s.receipts() == 1,
              "a full-volume victim's own final Host recopy protected it without its receipt");
        return;
    }
    s.fence();
    s.queue.completed_turn("b", "tag", 1, true);
    exhaust();
    older_busy = false;
    std::array<Victim, 2> plan{{{"a", "tag"}, {"b", "tag"}}};
    for (auto& victim : plan) victim.endpoint = s.witness(victim.session_sha256);
    s.queue.save_before_eviction(plan);
    exhaust();
    s.queue.save_before_eviction(plan);
    check(s.receipts() == plan.size() && std::ranges::all_of(plan, [](const auto& victim) {
              return victim.outcome == Outcome::Abandoned && victim.reason == Reason::Capacity;
          }), "a coordinator lease return protected a full-volume peer without its receipt");
}

void untagged_save_wakes_claimant() {
    std::binary_semaphore held{0}, resume{0};
    Scenario scenario([&](auto, unsigned) {
        held.release();
        resume.acquire();
        return AutomaticCheckpointResult{"tag", Reason::Quota, false, false, true};
    });
    scenario.queue.completed_turn("owner", "", 1, true);
    check(held.try_acquire_for(1500ms), "untagged save did not start");
    const auto waiting = scenario.ask("owner");
    resume.release();
    scenario.await_wakes(1); // no release, new turn or timer to wake the claimant
    check(waiting.outcome == Outcome::Pending && scenario.ask("owner").outcome == Outcome::Pending,
          "untagged in-flight save granted release");
    scenario.queue.published("owner", "tag");
    const auto saved = scenario.ask("owner");
    check(saved.outcome == Outcome::Settled && saved.reason == Reason::None,
          "newly claimed pinned tag did not accept its publication");
}
} // namespace

int main() {
    return run([] {
        retry_sources(); bounded_pressure(); promoted_busy_saves_retry_under_pressure();
        window_and_full_table(); stop_during_loss_receipt(); recovery_at_loss_boundary(); receipt_belongs_to_turn();
        untagged_save_wakes_claimant();
    }) | run([] { full_volume_peers(false); }) | run([] { full_volume_peers(true); });
}
