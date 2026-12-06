#include "serve/automatic_checkpoint_queue.h"

#include <algorithm>
#include <stdexcept>

namespace ninfer::serve {
namespace {
using Reason = runtime::DurableReason;
using Outcome = runtime::PressureCheckpointOutcome;
using Source = CheckpointProgressSource;

bool advanced(Source source, CheckpointSaveProgress from, CheckpointSaveProgress now) noexcept {
    switch (source) {
    case Source::None: return false;
    case Source::EngineOrStorage: return now.engine != from.engine || now.storage != from.storage;
    case Source::Storage: return now.storage != from.storage;
    case Source::Publication: return now.publication != from.publication;
    case Source::EngineOrPublication:
        return now.engine != from.engine || now.publication != from.publication;
    }
    return false;
}
} // namespace

// Publish a reusable-slot edge before returning to the caller, even when the
// coordinator is in unrelated I/O. Never call the engine with the queue locked.
class AutomaticCheckpointQueue::Lock : public std::unique_lock<std::mutex> {
public:
    explicit Lock(AutomaticCheckpointQueue& owner) : unique_lock(owner.signal_.mutex), owner_(owner) {}
    ~Lock() { if (owns_lock()) unlock(); }
    void unlock() {
        auto wakes = std::exchange(owner_.slot_wakes_, 0U);
        unique_lock::unlock();
        while (wakes--) try { owner_.notify_engine_(CheckpointQueueWake::SlotAvailable); } catch (...) {}
    }
private:
    AutomaticCheckpointQueue& owner_;
};

AutomaticCheckpointQueue::AutomaticCheckpointQueue(
    CheckpointQueueSignal& signal, Save save, Progress progress, std::function<void(CheckpointQueueWake)> notify_engine,
    Abandoned abandoned, Now now)
    : save_(std::move(save)), progress_(std::move(progress)), notify_engine_(std::move(notify_engine)),
      abandoned_(std::move(abandoned)), now_(std::move(now)), signal_(signal) {
    if (!save_ || !progress_ || !notify_engine_ || !abandoned_ || !now_)
        throw std::invalid_argument("checkpoint coordinator requires its providers");
    thread_ = std::thread([this] { run(); });
}

AutomaticCheckpointQueue::~AutomaticCheckpointQueue() { drain(); }

bool AutomaticCheckpointQueue::Entry::rearm_if_signalled(
    CheckpointSaveProgress now, std::uint64_t pin_releases) noexcept {
    const bool storage = now.storage != observed.storage;
    if ((phase == Phase::PinBlocked && (storage || pin_releases != observed_releases)) ||
        (phase == Phase::Settled && !abandoned &&
         ((reason == Reason::Quota && storage) ||
          (reason == Reason::TagMismatch && now.publication != observed.publication) ||
          ((reason == Reason::IoUnavailable || reason == Reason::Capacity) && storage))) ||
        (phase == Phase::Exhausted && reason == Reason::Capacity && storage)) {
        recovery_probe = phase == Phase::Settled &&
            (reason == Reason::Capacity || reason == Reason::Quota || reason == Reason::IoUnavailable);
        phase = Phase::Ready;
        return true;
    }
    return false;
}

bool AutomaticCheckpointQueue::Entry::retry_at_limit(CheckpointSaveProgress now) noexcept {
    if (!advanced(progress, observed, now)) return false;
    // Try the signalled opportunity without resetting the budget. If progress
    // keeps overtaking failed saves, protect the victim instead of spinning or losing it.
    phase = final_retry_used ? Phase::Settled : Phase::Ready;
    if (phase == Phase::Settled) observed = now; // do not spend this same signal again on the next scan
    final_retry_used = true;
    return true;
}

bool AutomaticCheckpointQueue::make_room() {
    if (entries_.size() < slot_limit) return true;
    for (auto at = entries_.begin(); at != entries_.end(); ++at) {
        const auto& entry = at->second;
        if (entry.retired() || (!entry.endpoint && entry.idle())) {
            entries_.erase(at);
            observe_slots(); // retirement may have raced the last coordinator scan
            return true;
        }
    }
    return false;
}

AutomaticCheckpointQueue::Entry* AutomaticCheckpointQueue::lookup(std::string_view key) {
    for (auto* table : {&entries_, &parked_}) {
        const auto at = table->find(key);
        if (at == table->end()) continue;
        if (!at->second.retired()) return &at->second;
        table->erase(at);
        observe_slots();
    }
    return nullptr;
}

bool AutomaticCheckpointQueue::activate(std::string_view key) {
    auto at = parked_.find(key);
    if (at == parked_.end()) return true;
    if (!make_room()) return false;
    entries_.insert(parked_.extract(at)); // no allocation, stable Entry address
    return true;
}

void AutomaticCheckpointQueue::park(std::string_view key) {
    auto at = entries_.find(key);
    if (at != entries_.end() && at->second.endpoint && at->second.idle())
        parked_.insert(entries_.extract(at));
    observe_slots();
}

void AutomaticCheckpointQueue::observe_slots() {
    const bool full = entries_.size() == slot_limit && std::ranges::none_of(entries_, [](const auto& item) {
        return item.second.retired() || (!item.second.endpoint && item.second.idle());
    });
    if (std::exchange(full_, full) && !full) {
        ++slot_wakes_;
    }
}

void AutomaticCheckpointQueue::completed_turn(std::string_view session, std::string_view tag,
                                              std::uint64_t order, bool worthwhile) noexcept {
    try {
        Lock lock(*this);
        if (stopping_) return;
        auto* old = lookup(session);
        if (old) {
            auto& entry = *old;
            if (order <= entry.notification_floor) return;
            if (entry.tag == tag) {
                entry.notification_floor = order;
                return;
            }
            // A stored Response that did not promote natively cannot refund the
            // older resident endpoint. An unversioned tag alone proves no advance either.
            if (entry.endpoint) return;
        }
        if (!worthwhile && (!old || old->idle())) {
            if (old) entries_.erase(entries_.find(session));
            return;
        }
        if (!old && !make_room()) return;
        Entry entry{.tag = std::string(tag), .revision = next_revision_++, .notification_floor = order};
        if (!old) entries_.emplace(session, std::move(entry));
        else *old = std::move(entry);
        observe_slots();
        signal_.changed.notify_all();
    } catch (const std::bad_alloc&) {}
}

void AutomaticCheckpointQueue::save_before_eviction(
    std::span<runtime::PressureCheckpointVictim> victims) noexcept {
    Lock lock(*this);
    // A verifier can hold a copied handler past detach. After the Stop latch
    // it must not consult even the Engine progress getter.
    if (stopping_) {
        for (auto& victim : victims) {
            victim.outcome = Outcome::Settled;
            victim.reason = Reason::Cancelled;
        }
        return;
    }
    const auto now = now_();
    const auto progress = progress_();
    for (auto& victim : victims) {
        victim.outcome = Outcome::Pending;
        victim.reason = Reason::None;
        if (victim.checkpoint_tag.empty()) {
            victim.outcome = Outcome::Settled;
            victim.reason = Reason::EmptyTag;
            continue;
        }
        auto* old = lookup(victim.session_sha256);
        if (victim.endpoint && !victim.endpoint->current()) {
            victim.outcome = Outcome::Settled;
            victim.reason = Reason::TagMismatch;
            continue;
        }
        const bool another_turn = old && old->endpoint && victim.endpoint &&
            (old->endpoint->lifetime.owner_before(victim.endpoint->lifetime) ||
             victim.endpoint->lifetime.owner_before(old->endpoint->lifetime));
        if (old && old->tag == victim.checkpoint_tag && !another_turn) {
            auto& entry = *old;
            if (victim.endpoint) {
                if (entry.endpoint && entry.endpoint->publication_order != victim.endpoint->publication_order) {
                    // Same live turn, different native installation. Do not carry an
                    // in-flight result or an unused loss grant into the new order.
                    entry.revision = next_revision_++;
                    entry.phase = Phase::Ready;
                    entry.abandoned = false;
                    entry.recovery_probe = false;
                    signal_.changed.notify_all();
                }
                entry.notification_floor = std::max(entry.notification_floor, victim.endpoint->publication_order);
                entry.endpoint = victim.endpoint;
            }
            // The verifier may see progress before the coordinator takes the wait lock.
            if (entry.rearm_if_signalled(progress, signal_.pin_releases))
                signal_.changed.notify_all();
            if (entry.phase != Phase::Settled && !activate(victim.session_sha256)) {
                victim.outcome = Outcome::Settled;
                victim.reason = Reason::Capacity;
                continue;
            }
            if (entry.phase == Phase::Settled) {
                victim.outcome = entry.abandoned && victim.endpoint ? Outcome::Abandoned : Outcome::Settled;
                victim.reason = entry.reason;
            }
            if (entry.pressure) {
                park(victim.session_sha256);
                continue;
            }
            entry.pressure = true;
            entry.pressed_at = now;
            // Automatic busy retries bound background work, not the pressure loss budget.
            entry.rearms -= entry.automatic_busy_rearms;
            if (entry.phase == Phase::Exhausted) {
                if (!entry.busy && entry.rearms == kCheckpointRetryRearms) {
                    entry.phase = Phase::RecordLoss;
                } else {
                    entry.phase = Phase::Deferred;
                    if (!entry.busy) ++entry.rearms;
                }
            }
            if (entry.phase == Phase::Deferred && !entry.busy && entry.progress != Source::Publication)
                entry.window_from = now;
            if (entry.phase == Phase::Deferred || entry.phase == Phase::RecordLoss)
                signal_.changed.notify_all();
            park(victim.session_sha256);
            continue;
        }
        // Only a newer native publication, not an unversioned consultation,
        // can supersede another tag's receipt.
        if (old && old->endpoint && !victim.endpoint) {
            victim.outcome = Outcome::Settled;
            victim.reason = Reason::TagMismatch;
            continue;
        }
        // An untagged initial save cannot be claimed by a particular Engine victim.
        if (old && old->tag.empty() && (old->phase == Phase::Ready || old->phase == Phase::Running))
            continue;
        try {
            if (old ? activate(victim.session_sha256) : make_room()) {
                Entry entry{.tag = std::string(victim.checkpoint_tag), .revision = next_revision_++,
                            .notification_floor = old ? old->notification_floor : 0,
                            .pressure = true, .pressed_at = now};
                if (victim.endpoint) {
                    entry.notification_floor = std::max(entry.notification_floor, victim.endpoint->publication_order);
                    entry.endpoint = victim.endpoint;
                }
                if (!old) entries_.emplace(victim.session_sha256, std::move(entry));
                else *old = std::move(entry);
                signal_.changed.notify_all();
                continue;
            }
        } catch (const std::bad_alloc&) {}
        // No producer owns this tag. Let the verifier use exact disk coverage or protect it.
        victim.outcome = Outcome::Settled;
        victim.reason = Reason::Capacity;
    }
    observe_slots();
    // Do not consume answers here: a peer may still be pending or same-tag proof may fail.
}

Outcome AutomaticCheckpointQueue::invalidate_saved(std::string_view session, std::string_view tag) noexcept {
    Lock lock(*this);
    auto* entry = lookup(session);
    if (stopping_ || !entry || entry->tag != tag) return Outcome::Settled;
    if (entry->phase == Phase::Settled && entry->reason == Reason::None) {
        entry->phase = Phase::Ready;
        entry->revision = next_revision_++;
    }
    if (entry->idle() || !activate(session)) return Outcome::Settled;
    observe_slots();
    signal_.changed.notify_all();
    return Outcome::Pending;
}

void AutomaticCheckpointQueue::published(std::string_view session, std::string_view tag) noexcept {
    Lock lock(*this);
    auto* old = lookup(session);
    if (!old || old->tag != tag) return;
    auto& entry = *old;
    const bool pending = entry.phase != Phase::Settled;
    entry.revision = next_revision_++; // an older in-flight refusal cannot undo the publication
    entry.phase = Phase::Settled;
    entry.reason = Reason::None;
    entry.abandoned = false;
    entry.recovery_probe = false;
    park(session);
    if (pending) {
        // A verifier may have observed Pending *after* the store's commit wake.
        lock.unlock();
        try { notify_engine_(CheckpointQueueWake::ProducerAnswer); } catch (...) {}
    }
}

void AutomaticCheckpointQueue::progress_changed() noexcept {
    // Synchronize with the worker's read of counters and transition into its wait.
    Lock lock(*this);
    if (full_) observe_slots(); // native retirement can free a slot while a different producer is running
    signal_.changed.notify_all();
}

void AutomaticCheckpointQueue::request_stop() noexcept {
    {
        std::lock_guard lock(signal_.mutex);
        if (stopping_.exchange(true)) return;
        signal_.changed.notify_all();
    }
    try { notify_engine_(CheckpointQueueWake::ProducerAnswer); } catch (...) {}
}

void AutomaticCheckpointQueue::drain() noexcept {
    request_stop();
    if (thread_.joinable()) thread_.join();
}

void AutomaticCheckpointQueue::run() {
    Lock lock(*this);
    // Only this thread compares Engine samples. Between saves the raw epoch includes
    // all our synchronous returns; none relieved contention for another coordinator save.
    std::uint64_t returned_leases = 0;
    const auto sample = [&] {
        auto progress = progress_();
        progress.engine -= returned_leases;
        return progress;
    };
    while (!stopping_) {
        const auto now = now_();
        const auto progress = sample();
        std::erase_if(entries_, [](const auto& row) { return row.second.retired(); });
        observe_slots();
        const auto pin_releases = signal_.pin_releases;
        for (auto at = parked_.begin(); at != parked_.end();) {
            auto item = at++;
            auto& entry = item->second;
            if (entry.retired()) parked_.erase(item);
            else if ((entry.rearm_if_signalled(progress, pin_releases) || entry.phase == Phase::Ready) && make_room())
                entries_.insert(parked_.extract(item));
        }
        auto deadline = Clock::time_point::max();
        auto selected = entries_.end();
        for (auto at = entries_.begin(); at != entries_.end(); ++at) {
            auto& entry = at->second;
            entry.rearm_if_signalled(progress, pin_releases);
            bool ready = entry.phase == Phase::Ready || entry.phase == Phase::RecordLoss;
            if (entry.phase == Phase::Deferred) {
                const bool signalled = advanced(entry.progress, entry.observed, progress);
                auto fire = entry.progress == Source::Publication ? Clock::time_point::max()
                    : entry.refused_at + kCheckpointRetryFallback;
                if (entry.window_from) {
                    const auto limit = *entry.window_from + kPressureRetryWindow;
                    if (now >= limit) {
                        entry.phase = Phase::RecordLoss;
                        entry.loss_limit = PressureAbandonLimit::Window;
                        ready = true;
                    }
                    fire = std::min(fire, limit);
                }
                const auto earliest = entry.pressure && entry.busy && entry.progress != Source::Publication
                    ? entry.refused_at + kBusyPressureRetrySpacing : entry.refused_at;
                if (signalled) fire = earliest;
                ready = ready || now >= fire;
                deadline = std::min(deadline, fire);
            }
            if (ready && (selected == entries_.end() ||
                          entry.revision < selected->second.revision))
                selected = at;
        }
        observe_slots();
        if (slot_wakes_) {
            lock.unlock();
            lock.lock();
            continue;
        }
        if (selected == entries_.end()) {
            if (deadline == Clock::time_point::max()) signal_.changed.wait(lock);
            else signal_.changed.wait_for(lock, deadline - now);
            continue;
        }
        const std::string key = selected->first;
        const auto revision = selected->second.revision;
        if (selected->second.phase == Phase::RecordLoss) {
            auto& entry = selected->second;
            if (entry.retry_at_limit(progress)) {
                if (entry.phase == Phase::Ready) continue;
            } else if (entry.receipt_spent || !entry.endpoint || entry.endpoint->save_only || !entry.endpoint->current()) {
                entry.phase = Phase::Settled;
            } else {
                // Charge the turn before calling out: publication can supersede
                // this attempt while the callback is running, but cannot refund it.
                entry.receipt_spent = true;
                const PressureAbandonment receipt{entry.reason, entry.loss_limit, entry.attempts,
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - entry.pressed_at).count()), abandoned_total_ + 1};
                lock.unlock();
                bool delivered = false;
                try { delivered = abandoned_(receipt); } catch (...) {}
                lock.lock();
                if (delivered) ++abandoned_total_;
                const auto live = entries_.find(key);
                if (stopping_ || live == entries_.end() || live->second.revision != revision) continue;
                auto& current = live->second;
                if (current.retry_at_limit(sample())) {
                    if (current.phase == Phase::Ready) continue;
                } else {
                    current.abandoned = delivered;
                    current.phase = Phase::Settled;
                }
            }
        } else {
            const auto tag = selected->second.tag;
            selected->second.phase = Phase::Running;
            lock.unlock();
            AutomaticCheckpointResult result;
            try { result = save_(key, tag.empty() ? std::nullopt : std::optional<std::string_view>(tag)); }
            catch (...) {}
            lock.lock();
            returned_leases += result.returned_lease; // even a superseded attempt returned its lease
            const auto live = entries_.find(key);
            if (stopping_ || live == entries_.end() || live->second.revision != revision) continue;
            auto& entry = live->second;
            if (entry.tag.empty()) entry.tag = std::move(result.tag);
            else if (!result.tag.empty() && entry.tag != result.tag) {
                result.reason = Reason::TagMismatch;
                result.awaiting_publication = false;
            }
            if (entry.tag.empty() && result.reason == Reason::None) result.reason = Reason::EmptyTag;
            entry.reason = result.reason;
            entry.refused_at = now_();
            ++entry.attempts;
            entry.progress = checkpoint_retry_progress(result.reason, result.awaiting_publication);
            entry.busy = result.reason == Reason::TransactionBusy ||
                (result.reason == Reason::Capacity && result.pinned_capacity);
            entry.observed = progress;
            const bool probe = std::exchange(entry.recovery_probe, false);
            if (probe && !entry.busy && !result.pinned_quota &&
                (result.reason == Reason::Capacity || result.reason == Reason::IoUnavailable || result.reason == Reason::Quota)) {
                entry.phase = Phase::Settled; // one attempt per real storage event, not a fresh retry chain
            } else if (result.reason == Reason::Quota && result.pinned_quota) {
                entry.phase = Phase::PinBlocked;
                entry.observed_releases = pin_releases;
                entry.window_from.reset();
            } else if (entry.progress != Source::None) {
                const bool unmetered = result.awaiting_publication || (entry.pressure && entry.busy);
                if (unmetered) entry.window_from.reset();
                else if (entry.pressure && !entry.window_from) entry.window_from = entry.refused_at;
                if (!unmetered && entry.rearms == kCheckpointRetryRearms) {
                    entry.phase = entry.pressure ? Phase::RecordLoss : Phase::Exhausted;
                    entry.loss_limit = PressureAbandonLimit::Budget;
                } else {
                    if (!unmetered) {
                        ++entry.rearms;
                        if (entry.busy) ++entry.automatic_busy_rearms;
                    }
                    entry.phase = Phase::Deferred;
                }
            } else entry.phase = Phase::Settled;
            // An unclaimed first attempt has finished: a verifier parked on it
            // can now claim the tag, even if the result itself remains deferred.
            if (entry.phase != Phase::Settled && !tag.empty()) {
                park(key);
                continue;
            }
        }
        park(key);
        // A refusal which is still pending announces no progress and never wakes itself.
        lock.unlock();
        try { notify_engine_(CheckpointQueueWake::ProducerAnswer); } catch (...) {}
        lock.lock();
    }
}

} // namespace ninfer::serve
