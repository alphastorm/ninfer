#pragma once

#include "runtime/engine/checkpoint_control.h"

#include <array>
#include <condition_variable>
#include <system_error>
#include <thread>
#include <tuple>

namespace ninfer::runtime {

struct CheckpointVictim {
    std::string digest, tag;
    std::optional<PressureEndpoint> endpoint;
    auto key() const noexcept {
        return std::tuple<const std::string&, const std::string&, std::uint64_t>{
            digest, tag, endpoint ? endpoint->publication_order : 0};
    }
    auto operator<=>(const CheckpointVictim& other) const noexcept { return key() <=> other.key(); }
    bool operator==(const CheckpointVictim& other) const noexcept { return key() == other.key(); }
};

struct CheckpointProofPins {
    std::shared_ptr<CheckpointProofPins> next;
};
enum class CheckpointAccess { Granted, Pending, Protected };
struct CheckpointPermission {
    CheckpointPermission(CheckpointAccess access = CheckpointAccess::Granted) : access(access) {}
    explicit operator bool() const noexcept { return access == CheckpointAccess::Granted; }
    CheckpointPermission(CheckpointPermission&&) noexcept = default;
    CheckpointPermission(const CheckpointPermission&) = delete;
    ~CheckpointPermission() {
        guards.clear();
        if (pins) retire(owner, std::move(pins));
    }
    CheckpointAccess access;
    // Terminal facts only, never authority to spend a proof or an abandonment.
    std::vector<CheckpointVictim> denied;
    // Excluded only from this planning pass, never from the request's retained cut.
    std::vector<CheckpointVictim> unavailable;
    std::shared_ptr<CheckpointProofPins> pins;
    void* owner = nullptr;
    void (*retire)(void*, std::shared_ptr<CheckpointProofPins>) noexcept = nullptr;
    std::vector<CurrentGenerationGuard> guards;
};

// One background verifier, one coalesced job per selected victim set. A replanned
// closure must settle as a whole; an abandoned closure must not pin store quota.
class CheckpointPressure {
public:
    enum class Purpose { Admission, Execution, Capture };
    using ScanEpoch = std::array<std::uint64_t, 4>;
private:
    struct Demand {
        std::uint64_t request;
        Purpose purpose;
        std::uint64_t pass;
    };
    using Names = std::vector<CheckpointVictim>;
    using ReadEpoch = std::pair<std::uint64_t, std::uint64_t>; // notification and published proof revisions
    using Proofs = std::vector<std::unique_ptr<ReclaimableSessionProof>>;
    enum class State { Queued, QueuedPending, Running, Pending, Unreadable, Protected, Ready };
    struct HeldProof {
        std::size_t victim;
        std::unique_ptr<ReclaimableSessionProof> proof;
    };
    struct Job : CheckpointProofPins {
        explicit Job(Names targets) : names(std::move(targets)) {}
        const Names names;
        State state = State::Queued;
        std::uint64_t revision = 0;
        ScanEpoch terminal_epoch{};
        std::optional<ReadEpoch> guard_retry;
        std::optional<ReadEpoch> read_retry;
        std::vector<HeldProof> proofs;
        Names denied;
        Names unavailable;
        std::vector<Demand> waiters;
    };
    // A job evicted from the bounded cache after spending its read budget at this
    // epoch. It pins nothing. It keeps that budget for the scans that
    // consulted it, so a scan beyond the cache ends instead of reading again.
    struct Spent {
        Demand demand;
        Names names, unavailable;
        ReadEpoch epoch;
    };
    auto spent_for(const Demand& demand, const Names& names, ReadEpoch epoch) {
        return std::ranges::find_if(spent_, [&](const Spent& s) {
            return s.epoch == epoch && s.demand.request == demand.request &&
                   s.demand.purpose == demand.purpose && s.names == names;
        });
    }
public:
    // Worker-only. A planning pass may try several alternatives. Keep just the jobs
    // that this request still needs, without invalidating another request's interest.
    class Selection {
    public:
        Selection(CheckpointPressure* pressure, std::uint64_t request, Purpose purpose)
            : pressure_(pressure), demand_{request, purpose, pressure ? ++pressure->pass_ : 0} {
            if (pressure_) previous_ = std::exchange(pressure_->selection_, &demand_);
        }
        Selection(const Selection&) = delete;
        ~Selection() {
            if (!pressure_) return;
            pressure_->selection_ = previous_;
            pressure_->withdraw_if([&](const Demand& d) {
                return d.request == demand_.request && d.purpose == demand_.purpose &&
                       d.pass != demand_.pass;
            });
        }
    private:
        CheckpointPressure* pressure_;
        Demand demand_;
        const Demand* previous_ = nullptr;
    };
    void withdraw(std::uint64_t request) {
        withdraw_if([&](const Demand& d) { return d.request == request; });
    }
    using Validate = std::function<ProofStatus(ReclaimableSessionProof&, const DurableLimits&)>;
    CheckpointPressure(Validate validate, std::function<void()> wake)
        : validate_(std::move(validate)), wake_(std::move(wake)), verifier_([this] { run(); }) {}
    ~CheckpointPressure() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_one();
        verifier_.join();
    }
    void handler(std::shared_ptr<PressureCheckpointHandler> value) {
        std::lock_guard lock(mutex_);
        handler_.swap(value);
        configured_ = handler_ || oracle_;
        retire_jobs();
    }
    void oracle(std::shared_ptr<const ReclaimableSessionOracle> value) {
        std::lock_guard lock(mutex_);
        oracle_.swap(value);
        configured_ = handler_ || oracle_;
        retire_jobs();
    }
    bool configured() const noexcept { return configured_.load(); }
    // Worker-only. Native and publication changes re-open old jobs. A verifier
    // wake (or a producer reporting another terminal result) is not new coverage.
    std::optional<ScanEpoch> scan_epoch(std::uint64_t catalog, std::uint64_t replacement) {
        if (!selection_ || !configured()) return {};
        std::lock_guard lock(mutex_);
        const std::pair native{catalog, replacement};
        if (native_ != native) {
            native_ = native;
            ++revision_;
        }
        return terminal_epoch_locked();
    }
    void notified() {
        std::lock_guard lock(mutex_);
        ++revision_;
    }

    // Space recovery has no terminal-loss exception and never enqueues another save.
    // The caller executes this on its I/O thread and retains the returned readers through quota.
    bool prove(const Names& names, const DurableLimits& limits, Proofs& out) const {
        std::shared_ptr<const ReclaimableSessionOracle> oracle;
        {
            std::lock_guard lock(mutex_);
            oracle = oracle_;
        }
        if (!oracle) return false;
        for (const auto& name : names) {
            auto found = oracle->pin_recoverable(name.digest, name.tag);
            if (found.status != ProofStatus::Available || verify(*found.proof, limits) != ProofStatus::Available) return false;
            out.push_back(std::move(found.proof));
        }
        return true;
    }

    CheckpointPermission permit(Names names, bool admission_scan = false) {
        if (names.empty()) return {};
        const auto unprovable = [&] {
            CheckpointPermission result{CheckpointAccess::Protected};
            result.denied = std::move(names);
            return result;
        };
        if (!selection_) return unprovable();
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        std::lock_guard lock(mutex_);
        if (!handler_ && !oracle_) return unprovable();
        const auto epoch = read_epoch_locked();
        const auto spent = spent_for(*selection_, names, epoch);
        const bool exhausted = spent != spent_.end();
        if (exhausted) spent->demand.pass = selection_->pass;
        auto it = std::ranges::find_if(jobs_, [&](const auto& j) { return j->names == names; });
        if (it == jobs_.end()) {
            // A spent budget bars a new read, not a live verdict or producer.
            if (exhausted) {
                CheckpointPermission result{CheckpointAccess::Protected};
                result.unavailable = spent->unavailable;
                return result;
            }
            // Old plans cannot keep generations pinned after the owning RAM name disappears.
            if (jobs_.size() >= kDurableMaxPoints) {
                const auto& oldest = *jobs_.front();
                std::erase_if(spent_, [&](const Spent& s) { return s.epoch != epoch; });
                if (oldest.state == State::Unreadable && oldest.read_retry == epoch) {
                    const auto& unavailable = oldest.unavailable.empty() ? oldest.names : oldest.unavailable;
                    for (const auto& waiter : oldest.waiters) {
                        const auto prior = spent_for(waiter, oldest.names, epoch);
                        if (prior == spent_.end()) spent_.push_back({waiter, oldest.names, unavailable, epoch});
                        else prior->unavailable = unavailable;
                    }
                }
                retire_locked(std::move(jobs_.front()));
                jobs_.erase(jobs_.begin());
            }
            it = jobs_.insert(jobs_.end(), std::make_shared<Job>(std::move(names)));
            has_jobs_ = true;
            cv_.notify_one();
        }
        auto& job = **it;
        const auto waiter = std::ranges::find_if(job.waiters, [&](const Demand& d) {
            return d.request == selection_->request && d.purpose == selection_->purpose;
        });
        if (waiter == job.waiters.end()) job.waiters.push_back(*selection_);
        else waiter->pass = selection_->pass;
        // Only a participating admission scan coalesces terminal completion
        // notifications. A direct permission probe must retry on its notification
        // even during publication, before the producer updates its epoch.
        if (job.state == State::Unreadable || (job.state == State::Pending && !job.unavailable.empty())) {
            // One fresh reader per notification epoch, including one immediate
            // retry. Persistent I/O failure grants nothing, but is not a fact to
            // retain in the request's terminal scan or a producer to wait on.
            if (exhausted || job.read_retry == epoch) {
                if (job.state == State::Pending) return {CheckpointAccess::Pending};
                CheckpointPermission result{CheckpointAccess::Protected};
                result.unavailable = job.unavailable.empty() ? job.names : job.unavailable;
                return result;
            }
            job.read_retry = epoch;
            requeue(job);
        } else if ((job.revision != revision_ &&
                    (job.state == State::Pending || (!admission_scan && job.state == State::Protected))) ||
                   (job.state == State::Protected && job.terminal_epoch != terminal_epoch_locked())) {
            requeue(job);
        }
        if (job.state == State::Protected) {
            CheckpointPermission result{CheckpointAccess::Protected};
            result.denied = job.denied;
            return result;
        }
        if (job.state != State::Ready) return {CheckpointAccess::Pending};
        CheckpointPermission result;
        result.guards.reserve(job.proofs.size());
        for (const auto& [victim, proof] : job.proofs) {
            auto guard = proof->try_guard_current();
            if (!guard) {
                // A writer can freeze a valid generation. Re-attest once; a
                // second failed guard neither proves absence nor promises a producer.
                if (job.guard_retry == epoch) {
                    job.state = State::Unreadable;
                    job.read_retry = epoch;
                    job.unavailable = {job.names[victim]};
                    result.unavailable = job.unavailable;
                    cv_.notify_one(); // drop this unspendable pin off-worker
                } else if (exhausted) {
                    result.unavailable = {job.names[victim]};
                    // Only an unspent waiter can use the guard retry. Detach
                    // spent waiters now so later withdrawal of the last
                    // unspent one also returns the observed pin to the verifier.
                    std::erase_if(job.waiters, [&](const Demand& d) {
                        const auto prior = spent_for(d, job.names, epoch);
                        if (prior == spent_.end()) return false;
                        prior->unavailable = result.unavailable;
                        return true;
                    });
                    if (job.waiters.empty()) {
                        retire_locked(std::move(*it));
                        jobs_.erase(it);
                        cv_.notify_one();
                    }
                } else {
                    job.guard_retry = epoch;
                    requeue(job);
                }
                result.guards.clear();
                result.access = result.unavailable.empty() ? CheckpointAccess::Pending : CheckpointAccess::Protected;
                return result;
            }
            result.guards.push_back(std::move(guard));
        }
        // Each victim contributed either a guarded generation or an abandonment.
        // An unused abandonment cannot survive the producer's no-loss latch.
        if (job.proofs.size() != job.names.size() && !handler_->allows_pressure_loss()) {
            requeue(job);
            return {CheckpointAccess::Pending};
        }
        result.pins = std::move(*it);
        result.owner = this;
        result.retire = [](void* self, std::shared_ptr<CheckpointProofPins> pins) noexcept {
            auto& coordinator = *static_cast<CheckpointPressure*>(self);
            std::lock_guard lock(coordinator.mutex_);
            coordinator.retire_locked(std::move(pins));
            coordinator.cv_.notify_one();
        };
        jobs_.erase(it);
        has_jobs_ = !jobs_.empty() || !spent_.empty();
        return result;
    }

private:
    void requeue(Job& job) {
        job.state = job.state == State::Pending ? State::QueuedPending : State::Queued;
        cv_.notify_one();
    }
    static bool queued(State state) noexcept {
        return state == State::Queued || state == State::QueuedPending;
    }
    std::uint64_t terminal_revision_locked() const noexcept {
        const auto proof = handler_ ? handler_->terminal_revision() : std::nullopt;
        return proof.value_or(revision_);
    }
    ScanEpoch terminal_epoch_locked() const noexcept {
        return {providers_, terminal_revision_locked(), native_.first, native_.second};
    }
    ReadEpoch read_epoch_locked() const noexcept {
        // publish advances the terminal revision before it calls notified().
        return {revision_, terminal_revision_locked()};
    }
    bool only_spent_waiters(const Job& job) {
        if (spent_.empty()) return false;
        const auto epoch = read_epoch_locked();
        return std::ranges::all_of(job.waiters, [&](const Demand& d) {
            return spent_for(d, job.names, epoch) != spent_.end();
        });
    }
    template<class Abandoned>
    void withdraw_if(Abandoned abandoned) {
        if (!has_jobs_) return;
        std::lock_guard lock(mutex_);
        const auto removed = std::erase_if(jobs_, [&](auto& job) {
            std::erase_if(job->waiters, abandoned);
            if (!job->waiters.empty()) return false;
            retire_locked(job);
            return true;
        });
        const auto epoch = read_epoch_locked();
        std::erase_if(spent_, [&](const Spent& s) { return s.epoch != epoch || abandoned(s.demand); });
        has_jobs_ = !jobs_.empty() || !spent_.empty();
        if (removed) cv_.notify_one();
    }
    // A last reader can own file descriptors. Return it to the verifier without allocating
    // on the worker, after releasing the short-lived generation guards.
    void retire_locked(std::shared_ptr<CheckpointProofPins> pins) noexcept {
        pins->next = std::move(retired_);
        retired_ = std::move(pins);
    }
    void retire_jobs() noexcept {
        for (auto& job : jobs_) retire_locked(std::move(job));
        jobs_.clear();
        spent_.clear();
        has_jobs_ = false;
        ++providers_;
        ++revision_;
        cv_.notify_one();
    }
    ProofStatus verify(ReclaimableSessionProof& proof, const DurableLimits& limits) const noexcept {
        // Reader/codec exceptions describe the victim's generation, not the incoming
        // import or export. A corrupt victim must never quarantine a healthy target.
        try {
            const auto read = validate_(proof, limits);
            return read == ProofStatus::Available ? proof.attest() : read;
        } catch (const std::system_error&) {
            return ProofStatus::Transient;
        } catch (const std::bad_alloc&) {
            return ProofStatus::Transient;
        } catch (...) {}
        const auto reader = proof.reader();
        return reader ? failed_proof(reader->failure_reason()) : ProofStatus::Rejected;
    }
    static bool settled(const PressureCheckpointVictim& v) noexcept {
        return v.outcome == PressureCheckpointOutcome::Settled ||
               (v.outcome == PressureCheckpointOutcome::Abandoned && v.reason != DurableReason::None);
    }
    State resolve(const Names& names, const std::shared_ptr<PressureCheckpointHandler>& handler,
                 const std::shared_ptr<const ReclaimableSessionOracle>& oracle, std::vector<HeldProof>& out,
                 Names& denied, Names& unavailable) {
        std::vector<PressureCheckpointVictim> victims;
        victims.reserve(names.size());
        for (const auto& name : names)
            victims.push_back({.session_sha256 = name.digest, .checkpoint_tag = name.tag, .endpoint = name.endpoint});
        if (handler) handler->save_before_eviction(victims);
        else for (auto& victim : victims) victim.outcome = PressureCheckpointOutcome::Settled;
        bool pending = !std::ranges::all_of(victims, settled);
        for (std::size_t i = 0; i < victims.size(); ++i) {
            if (victims[i].outcome != PressureCheckpointOutcome::Settled) continue;
            const bool terminal = !handler || !oracle || victims[i].reason != DurableReason::None;
            auto found = oracle ? oracle->pin_recoverable(names[i].digest, names[i].tag) : ProofLookup{};
            const auto verification = found.status == ProofStatus::Available ?
                verify(*found.proof, found.proof->limits()) : found.status;
            if (verification != ProofStatus::Available) {
                // Invalidation can start a quota-limited replacement before it returns.
                found.proof.reset();
                out.clear();
                // A terminal refusal is not permission, nor a promise of a later save.
                // Independently proved current bytes can supersede it; otherwise reject
                // this plan rather than parking resident work on a nonexistent producer.
                if (verification == ProofStatus::Transient) {
                    unavailable.push_back(names[i]);
                } else if (terminal ||
                           handler->invalidate_saved(names[i].digest, names[i].tag) != PressureCheckpointOutcome::Pending) {
                    denied.push_back(names[i]);
                } else {
                    pending = true;
                }
            } else if (!pending && unavailable.empty() && denied.empty()) {
                out.push_back({i, std::move(found.proof)});
            }
        }
        return !denied.empty() ? State::Protected : pending ? State::Pending :
               !unavailable.empty() ? State::Unreadable : State::Ready;
    }
    void run() noexcept {
        std::unique_lock lock(mutex_);
        for (;;) {
            auto next = jobs_.end();
            cv_.wait(lock, [&] {
                if (stopping_ || retired_) return true;
                next = std::ranges::find_if(jobs_, [](const auto& j) {
                    return queued(j->state) || (j->state == State::Unreadable && !j->proofs.empty());
                });
                return next != jobs_.end();
            });
            if (retired_) {
                auto retired = std::move(retired_);
                lock.unlock();
                while (retired) retired = std::move(retired->next);
                lock.lock();
                continue;
            }
            if (stopping_) return;
            auto job = *next;
            // A spent waiter can share running work, but cannot start a read.
            // Decide under the same lock as withdrawal and the Running transition.
            const bool discard = queued(job->state) && only_spent_waiters(*job);
            if (discard) {
                if (job->state == State::QueuedPending) {
                    // The retry never ran. Keep the witnessed producer and let
                    // a future unspent waiter fund the missing peer read.
                    job->state = State::Pending;
                    job->read_retry.reset();
                } else jobs_.erase(next);
            }
            auto proofs = std::move(job->proofs);
            if (discard || job->state == State::Unreadable) {
                lock.unlock();
                proofs.clear();
                job.reset();
                if (discard) wake_();
                lock.lock();
                continue;
            }
            job->state = State::Running;
            job->revision = revision_;
            job->terminal_epoch = terminal_epoch_locked();
            auto handler = handler_;
            auto oracle = oracle_;
            Names denied, unavailable;
            lock.unlock();
            proofs.clear(); // a failed current guard must not keep the previous attempt pinned
            auto verdict = State::Unreadable;
            try { verdict = resolve(job->names, handler, oracle, proofs, denied, unavailable); } catch (...) {}
            if (verdict != State::Ready) proofs.clear();
            lock.lock();
            const bool live = std::ranges::find(jobs_, job) != jobs_.end();
            if (live) {
                job->proofs.swap(proofs);
                job->denied.swap(denied);
                job->unavailable.swap(unavailable);
                job->state = verdict;
            }
            const bool wake = live && (verdict != State::Pending || job->revision != revision_ ||
                                       (!job->unavailable.empty() && job->read_retry != read_epoch_locked()));
            lock.unlock();
            if (wake) wake_();
            proofs.clear();
            job.reset();
            handler.reset();
            oracle.reset();
            lock.lock();
        }
    }
    Validate validate_;
    std::function<void()> wake_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::shared_ptr<Job>> jobs_;
    std::vector<Spent> spent_;
    std::atomic<bool> has_jobs_{false};
    std::atomic<bool> configured_{false};
    const Demand* selection_ = nullptr; // worker-only, never read by verifier or I/O callers
    std::uint64_t pass_ = 0;
    std::shared_ptr<CheckpointProofPins> retired_;
    std::shared_ptr<PressureCheckpointHandler> handler_;
    std::shared_ptr<const ReclaimableSessionOracle> oracle_;
    std::uint64_t revision_ = 0;
    std::uint64_t providers_ = 0;
    std::pair<std::uint64_t, std::uint64_t> native_{};
    bool stopping_ = false;
    std::thread verifier_;
};

} // namespace ninfer::runtime
