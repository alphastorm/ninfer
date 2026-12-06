#include "resource_manager_fixture.h"
#include "runtime/engine/scheduler.h"
#include "runtime/engine/checkpoint_space.h"
#include "runtime/engine/submission_capacity.h"

#include <atomic>
#include <future>
#include <semaphore>

namespace {
using namespace ninfer::runtime;
using namespace std::chrono_literals;

void held_prepare_and_drain() {
    CheckpointMailbox mailbox;
    CheckpointBorrows borrows;
    CheckpointBorrows::Pin pin;
    using Kind = CheckpointMailbox::Kind;
    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    auto call = [&](Kind kind, auto&& action) {
        return mailbox.call(mutex, wake, 1, [&] { return stopping; }, kind, action);
    };
    auto pending = [&] {
        std::unique_lock lock(mutex);
        require(wake.wait_for(lock, 2s, [&] { return mailbox.pending(); }), "prepare not enqueued");
    };
    Fixture f(16);
    auto h = f.program.add({1}, {}, Role::Continuation);
    f.publish(h);
    struct Borrow {
        bool cancelled = false;
        void cancel() noexcept { cancelled = true; }
    } op;
    struct Return : CheckpointCommands::Command {
        std::function<void()> release;
        void run() noexcept override { release(); }
    } give_back;
    give_back.release = [&] {
        borrows.remove(pin);
        f.program.contents[h.index].evictable = true;
    };
    auto reader = std::async(std::launch::async, [&] {
        return call(Kind::Prepare, [&] {
            borrows.add(pin, op);
            f.program.contents[h.index].evictable = false;
        });
    });
    pending();
    require(!call(Kind::Prepare, [] { throw std::logic_error("overbooked"); }),
            "bounded queue accepted a second prepare");
    for (int i = 0; i < 10; ++i)
        require(mailbox.boundary(mutex, [&] { return stopping; }, [] { return false; }, [] { return false; }),
                "conflicting start admitted ahead of held prepare");
    require(!mailbox.boundary(mutex, [&] { return stopping; }, [] { return true; }, [] { return false; }) && reader.get(),
            "retirement boundary did not serve prepare");
    require(!f.cache.erase(f.program, h), "reader lost its borrowed native contents");
    auto rejected = std::async(std::launch::async, [&] {
        return call(Kind::Prepare, [] { throw std::logic_error("stopped prepare ran"); });
    });
    pending();
    {
        std::lock_guard lock(mutex);
        stopping = true;
    }
    borrows.cancel();
    require(op.cancelled && !borrows.empty() && !f.cache.erase(f.program, h),
            "cancel prematurely retired last reader");
    auto retire = std::async(std::launch::async, [&] {
        require(!rejected.get(), "stop did not refuse queued prepare");
        mailbox.retire(mutex, wake, give_back);
    });
    mailbox.drain(mutex, wake, [&] { return !borrows.empty(); });
    retire.get();
    require(f.cache.erase(f.program, h), "last reader did not return its lease at stop");
}

void stopped_boundary_refuses_commit() {
    Fixture f(0);
    auto gate = std::make_shared<CheckpointGate>(std::string(64, 'a'));
    const auto h = f.program.add({1, 2}, {}, Role::Continuation);
    struct Point { Handle handle; DurablePointRole role; PrefixId prefix; };
    const std::array points{Point{h, DurablePointRole::Continuation, f.program.checkpoint_prefix(h)}};
    auto adoption = f.cache.prepare_adoption(gate, "one", 7, {}, points);
    CheckpointMailbox mailbox;
    std::mutex mutex;
    std::condition_variable wake;
    bool stopped = false, published = false;
    struct Return final : CheckpointCommands::Command {
        bool released = false;
        void run() noexcept override { released = true; }
    } lease;
    auto commit = std::async(std::launch::async, [&] {
        DurableImportResult result{.reason = DurableReason::Cancelled};
        mailbox.call(mutex, wake, 1, [&] { return stopped; }, CheckpointMailbox::Kind::Control, [&] {
            if (f.cache.install_import(*adoption, 1, [&] { return published = true; }))
                result = {DurableImportState::Imported, DurableReason::None};
        });
        mailbox.retire(mutex, wake, lease);
        return result;
    });
    auto pending = [&] {
        std::unique_lock lock(mutex);
        wake.wait(lock, [&] { return mailbox.pending(); });
        return lock;
    };
    { auto lock = pending(); stopped = true; }
    const auto boundary = [&] {
        mailbox.boundary(mutex, [&] { return stopped; }, [] { return true; }, [] { return false; });
    };
    boundary(); // Worker had passed its stop check. This is not teardown/drain.
    (void)pending();
    boundary();
    require(commit.get().reason == DurableReason::Cancelled && !published && lease.released &&
            f.cache.export_points(*gate).empty(), "closed boundary adopted a restore or stranded its lease");
}

void busy_borrow_yields_to_compute() {
    CheckpointMailbox mailbox;
    std::mutex mutex;
    std::condition_variable wake;
    bool granted = true;
    std::size_t arrivals = 0;
    auto prepare = [&] {
        bool borrowed = false;
        mailbox.call(mutex, wake, 2, [&] { ++arrivals; return false; }, CheckpointMailbox::Kind::Prepare,
                     [&] { borrowed = !granted; });
        return borrowed;
    };
    auto first = std::async(std::launch::async, prepare);
    auto queued = [&](unsigned n) {
        std::unique_lock lock(mutex);
        wake.wait(lock, [&] { return arrivals == n; });
    };
    queued(1);
    auto second = std::async(std::launch::async, prepare);
    queued(2);
    auto boundary = [&] {
        return mailbox.boundary(mutex, [] { return false; }, [] { return true; }, [] { return false; });
    };
    if (!boundary()) granted = false; // Frozen prefill consumes its grant on this scheduling turn.
    boundary();
    require(!first.get() && second.get(), "checkpoint backlog retried on the same conflicting grant");
}

void publication_deadline_releases_credit() {
    CheckpointSessions sessions;
    auto gate = sessions.get(std::string(64, 'a'));
    gate->tag = "one";
    auto token = sessions.epoch(gate->digest);
    std::binary_semaphore preparing{0}, replacing{0}, finish{0};
    auto writer = std::async(std::launch::async, [&] {
        preparing.acquire();
        return sessions.publish(gate->digest, "one", token, [&] {
            replacing.release();
            return finish.try_acquire_for(3s);
        });
    });
    SubmissionCapacity capacity;
    std::mutex mutex;
    std::condition_variable wake;
    bool stale_enqueued = false, independent_enqueued = false;
    auto submit = [&](CheckpointGate* target, auto prepare, auto enqueue) {
        capacity.submit(mutex, wake, 1, target, std::chrono::steady_clock::now() + 150ms,
            {}, [] { return false; }, [] { return false; }, [] {}, prepare, enqueue);
    };
    bool expired = false;
    try {
        submit(gate.get(), [&] { preparing.release(); replacing.acquire(); }, [&] { stale_enqueued = true; });
    } catch (const ninfer::RequestError& error) { expired = error.kind() == ninfer::RequestErrorKind::QueueTimeout; }
    submit(nullptr, [] {}, [&] { independent_enqueued = true; });
    finish.release();
    require(writer.get().state == DurableExportState::Exported && expired && !stale_enqueued &&
            independent_enqueued && !capacity.preparing() && !gate->active && gate->observed() == token.value,
            "expired submit blocked independent admission or invalidated the saved endpoint");
}

void replace_while_retiring() {
    CheckpointSessions sessions;
    const std::string digest(64, 'd');
    auto gate = sessions.get(digest);
    gate->tag = "old";
    auto token = sessions.epoch(digest);
    std::binary_semaphore entered{0}, finish{0};
    auto published = std::async(std::launch::async, [&] {
        return sessions.publish(digest, "old", token, [&] {
            entered.release();
            return finish.try_acquire_for(2s);
        });
    });
    require(entered.try_acquire_for(2s), "replace never entered gate");
    {
        std::lock_guard lock(gate->mutex);
        gate->advance(); // overlap the already-linearized replace; worker must not wait for fsync
    }
    auto after = sessions.epoch(digest);
    finish.release();
    require(published.get().state == DurableExportState::Exported && after.value != token.value &&
            after.value == sessions.epoch(digest).value, "replace lost or blocked a racing retirement");
    require(sessions.publish(digest, "old", token, [] { return true; }).state == DurableExportState::Stale,
            "retired capture could publish a second time");
}

void spare_admission() {
    struct Request {
        using SequenceHandle = unsigned;
        std::uint64_t id;
        unsigned admission_bypasses = 0;
    };
    Scheduler<Request> scheduler;
    auto first = std::make_shared<Request>(1), second = std::make_shared<Request>(2),
         fresh = std::make_shared<Request>(3);
    std::deque pending{first, second, fresh};
    for (auto member : {first, second}) {
        scheduler.admitted(pending, *member, 2);
        pending.pop_front();
    }
    scheduler.require_progress(1);
    bool available = false;
    auto boundary = [&](bool recovering) {
        scheduler.handoff(true, recovering, [&] { available = true; }, [&] {
            const auto candidates = scheduler.fresh_candidates(pending, 2);
            require(available && candidates.front() == fresh && scheduler.progress_owner() == 2,
                    "fresh work stole the outgoing service grant");
            scheduler.admitted(pending, *fresh, 2);
            pending.pop_front();
        });
    };
    boundary(false);
    scheduler.served(1, scheduler.service_quantum_ns);
    boundary(true);
    require(!available && !pending.empty(), "unfinished recovery admitted fresh work");
    scheduler.begin_admission_scan();
    boundary(false);
    require(available && pending.empty() && scheduler.progress_owner() == 2,
            "eligible fresh arrival starved behind a still-active pressure owner");
}

void stored_lineage_and_restore() {
    Fixture f(0);
    CheckpointSessions sessions;
    const std::string digest(64, 'a');
    auto gate = sessions.get(digest);
    const Base base{.tokens = {1, 2}, .advice = {.session_key = 1}};
    auto first = f.program.add({1}, {}, Role::Continuation);
    auto owner = f.publish(first, 1);
    f.cache.finished_candidate(owner, gate, "one");
    require(f.cache.export_points(*gate).empty(), "native finish acknowledged HTTP publication");
    require(!f.source(base, first).source.consume_source, "unacknowledged native point was moved");
    f.cache.resolve_candidate(digest, "one", true);
    const auto old = sessions.epoch(digest);
    auto make_candidate = [&](std::string tag) {
        auto point = f.program.add({1, 2}, {}, Role::Continuation);
        auto next = f.begin(base, first);
        f.cache.publish(f.program, next, point);
        f.cache.finish(f.program, next, base, f.next_order);
        f.cache.finished_candidate(next, gate, std::move(tag));
        return point;
    };
    make_candidate("abandoned");
    require(f.cache.export_points(*gate) == std::vector{first}, "fork consumed last acknowledged source");
    f.cache.resolve_candidate(digest, "abandoned", false);
    const auto expired = make_candidate("expired");
    const auto deadline = f.cache.settlement_deadline();
    f.cache.expire_settlements(deadline);
    f.cache.resolve_candidate(digest, "expired", true);
    require(f.cache.export_points(*gate) == std::vector{first} && old.value == gate->observed() &&
            f.program.valid_checkpoint(expired) && f.cache.permit({&expired, 1}) &&
            f.cache.settlement_deadline() == std::chrono::steady_clock::time_point::max(),
            "expiry revoked a live record, changed publication, or left a settlement armed");
    make_candidate("late");
    auto newest = make_candidate("newest");
    f.cache.resolve_candidate(digest, "newest", true);
    f.cache.resolve_candidate(digest, "late", true);
    require(f.cache.export_points(*gate) == std::vector{newest}, "late HTTP publication regressed owner");
    bool invoked = false;
    require(sessions.publish(digest, "one", old, [&] { invoked = true; return true; }).reason ==
            DurableReason::StalePublication && !invoked, "stale epoch replaced current");
    auto other = sessions.epoch(std::string(64, 'b'));
    other.value = gate->epoch;
    require(sessions.publish(digest, "newest", other, [&] { invoked = true; return true; }).state ==
            DurableExportState::Stale && !invoked, "matching numeric epoch accepted a foreign gate");
    require(sessions.publish(digest, "newest", sessions.epoch(digest), [] { return false; }).state ==
            DurableExportState::Refused, "pointer sync failure acknowledged");

    struct Imported { Handle handle; DurablePointRole role; PrefixId prefix; };
    std::vector<Imported> staged;
    for (auto role : {DurablePointRole::InputReplay, DurablePointRole::Continuation}) {
        auto h = f.program.add({7,8}, {}, role == DurablePointRole::InputReplay ?
                                              Role::InputReplay : Role::Continuation);
        staged.push_back({h, role, f.program.checkpoint_prefix(h)});
    }
    auto restored = sessions.get(std::string(64, 'c'));
    const auto published = f.cache.statistics().continuation.published;
    auto plan = f.cache.prepare_adoption(restored, "restored", 7, 3, staged);
    require(!f.cache.install_import(*plan, 9, [] { return false; }) &&
            f.cache.statistics().continuation.published == published &&
            f.cache.export_points(*restored).empty(), "failed native commit left indexed points");
    require(f.cache.install_import(*plan, 10, [] { return true; }),
            "complete native set not adopted");
    auto matches = [&](std::uint64_t principal) {
        Base input{.tokens = {7,8,9}, .advice = {.session_key=7, .reuse_scope=7,
                                                 .shared_reuse_scope=principal}};
        return f.cache.candidates(f.program, input);
    };
    require(matches(9).front().source.reused_tokens == 0 &&
            matches(3).front().source.reused_tokens == 2 &&
            !matches(3).front().source.consume_source, "import lost scope or allowed Move of named state");
}

void promotion_enables_host_victim() {
    Fixture f(24);
    const auto gate = std::make_shared<CheckpointGate>(std::string(64, 'a'));
    const auto host_endpoint = [&](unsigned token, unsigned bytes, const char* tag) {
        const auto h = f.program.add({token}, {f.program.host_block(bytes)}, Role::Continuation);
        f.program.contents[h.index].device_state = false;
        f.program.contents[h.index].main_pages = 0;
        f.cache.finished_candidate(f.publish(h), gate, tag);
        return h;
    };
    const auto old = host_endpoint(1, 16, "old");
    f.cache.resolve_candidate(gate->digest, "old", true);
    const auto newer = host_endpoint(2, 8, "new");
    const auto gpu = f.program.add({3, 4, 5, 6}, {}, Role::Continuation);
    const auto keep = std::make_shared<CheckpointGate>(std::string(64, 'b'));
    f.program.contents[gpu.index].demotion_bytes = 16;
    // This case prices disjoint State transfers. Its resident KV is not movable.
    f.program.contents[gpu.index].demotion_page_limit = 0;
    f.cache.finished_candidate(f.publish(gpu), keep, "keep");
    f.cache.resolve_candidate(keep->digest, "keep", true);

    // Only the old Host endpoint can pay for one lossless Device demotion.
    // Neither its Host destination nor a second Device unit is free afterward.
    for (const auto demand : {f.program.pressure(2), f.program.pressure(1, 8)})
        require(f.cache.reclaim(f.program, demand) == ReclaimProgress::Protected &&
                !f.cache.waiting_for_checkpoint, "partial demotion justified a settlement wait");
    const auto demand = f.program.pressure(1);
    require(f.cache.reclaim(f.program, demand) == ReclaimProgress::Deferred &&
            f.cache.waiting_for_checkpoint && f.program.released.empty() && f.program.demoted.empty() &&
            f.cache.export_points(*gate) == std::vector{old},
            "promotion was not quoted through a read-only Host-victim demotion");

    // Two disjoint moves can also share that destination. The abandoned endpoint
    // has room for only one move; charging its eight bytes twice is not legal.
    const auto second = f.program.add({7, 8, 9}, {}, Role::Continuation);
    const auto other_gate = std::make_shared<CheckpointGate>(std::string(64, 'c'));
    f.program.contents[second.index].demotion_bytes = 12;
    f.program.contents[second.index].demotion_page_limit = 0;
    f.program.contents[gpu.index].demotion_bytes = 8;
    f.cache.finished_candidate(f.publish(second), other_gate, "second");
    f.cache.resolve_candidate(other_gate->digest, "second", true);
    const auto both = f.program.pressure(2);
    f.cache.waiting_for_checkpoint = false;
    require(f.cache.reclaim(f.program, both) == ReclaimProgress::Protected &&
            !f.cache.waiting_for_checkpoint, "two moves spent the same Host bytes twice");
    f.program.contents[second.index].demotion_bytes = 8;
    require(f.cache.reclaim(f.program, both) == ReclaimProgress::Deferred &&
            f.program.demoted.empty() && f.program.released.empty(),
            "promotion did not quote the joint Host destination");
    f.cache.resolve_candidate(gate->digest, "new", true);
    for (unsigned move = 0; move < 2 && !f.program.assess(both.demand).feasible(); ++move)
        require(f.cache.reclaim(f.program, both) == ReclaimProgress::Changed, "real demotion did not start");
    require(f.program.assess(both.demand).feasible() && !f.program.valid_checkpoint(old) &&
            f.program.valid_checkpoint(gpu) && f.program.valid_checkpoint(second) &&
            f.cache.export_points(*gate) == std::vector{newer},
            "settled replacement did not admit the real lossless demotion");
}

void destructive_plans() {
    promotion_enables_host_victim();
    Fixture f(16);
    auto host = f.program.add({1}, {f.program.host_block(16)}, Role::Continuation);
    f.program.contents[host.index].device_state = false;
    f.program.contents[host.index].main_pages = 0;
    auto gpu = f.program.add({2,3});
    f.program.contents[gpu.index].demotion_bytes = 8;
    f.program.contents[gpu.index].release_blocked = true;
    auto owner = f.publish(host);
    f.publish(gpu);
    auto gate = std::make_shared<CheckpointGate>(std::string(64, 'b'));
    f.cache.finished_candidate(owner, gate, "endpoint");
    f.cache.resolve_candidate(gate->digest, "endpoint", true);
    require(!f.cache.erase(f.program, host) && f.program.valid_checkpoint(host),
            "direct removal bypassed named victim proof");
    require(f.cache.reclaim(f.program, f.program.pressure(1)) == ReclaimProgress::Protected &&
            !f.cache.waiting_for_checkpoint && f.program.released.empty() && f.program.demoted.empty(),
            "Host victim of a Device demotion vanished before proof");
    Fixture isolated(0);
    auto h = isolated.program.add({3}, {}, Role::Continuation);
    isolated.cache.finished_candidate(isolated.publish(h), gate, "pending");
    require(isolated.cache.reclaim(isolated.program, isolated.program.pressure(1)) == ReclaimProgress::Deferred &&
            isolated.cache.waiting_for_checkpoint && isolated.program.valid_checkpoint(h),
            "isolated release did not wait for HTTP settlement");
    auto permanent = isolated.program.add({4}, {}, Role::Continuation);
    auto stored = std::make_shared<CheckpointGate>(std::string(64, 'f'));
    isolated.cache.finished_candidate(isolated.publish(permanent), stored, "stored");
    isolated.cache.resolve_candidate(stored->digest, "stored", true);
    isolated.cache.waiting_for_checkpoint = false;
    for (const auto closure : {std::array{h, permanent}, std::array{permanent, h}})
        require(isolated.cache.permit(closure).access == CheckpointAccess::Protected &&
                !isolated.cache.waiting_for_checkpoint, "mixed closure waited for a dormant verifier");
    require(isolated.cache.reclaim(isolated.program, isolated.program.pressure(3)) == ReclaimProgress::Protected &&
            !isolated.cache.waiting_for_checkpoint && isolated.program.released.empty(),
            "partially sufficient settlement consumed or deferred a permanently protected plan");

    Fixture lineage(0);
    auto prior = lineage.program.add({5}, {}, Role::Continuation);
    lineage.program.contents[prior.index].main_pages = 3;
    auto session = std::make_shared<CheckpointGate>(std::string(64, 'd'));
    lineage.cache.finished_candidate(lineage.publish(prior), session, "old");
    lineage.cache.resolve_candidate(session->digest, "old", true);
    auto successor = lineage.program.add({6}, {}, Role::Continuation);
    lineage.cache.finished_candidate(lineage.publish(successor), session, "new");
    // Promotion frees four units, abandonment two. Neither frees five.
    require(lineage.cache.reclaim(lineage.program, lineage.program.pressure(5)) == ReclaimProgress::Protected &&
            !lineage.cache.waiting_for_checkpoint, "reclaim combined mutually exclusive settlements");
    auto optional = lineage.cache.begin_reclaim(lineage.program, {}, {ReclaimPurpose::OptionalWrite});
    require(lineage.cache.reclaim(lineage.program, lineage.program.pressure(3), {}, optional) ==
                ReclaimProgress::Protected && !lineage.cache.waiting_for_checkpoint &&
            lineage.program.released.empty(), "optional work waited for a promotion or spent its victims");

    enum class Plan { DeviceCapture, HostCapture, Pause };
    for (auto plan_type : {Plan::DeviceCapture, Plan::HostCapture, Plan::Pause}) {
        Fixture capture(16);
        auto pin = capture.program.add({19}, {capture.program.host_block(16)}, Role::Continuation);
        auto token = capture.publish(pin);
        auto name = std::make_shared<CheckpointGate>(std::string(64, 'e'));
        auto cursor = capture.cache.begin_reclaim(capture.program);
        auto need = capture.program.pressure(1);
        auto group = plan_type == Plan::DeviceCapture ? capture.cache.capture_victims(capture.program, need, cursor) :
            plan_type == Plan::HostCapture ? capture.cache.host_victims(capture.program, 16, {}, {}, {}, {}, &cursor) :
                             capture.cache.pause_victims(capture.program, need.demand, cursor);
        require(group && *group == std::vector{pin}, "fixture did not select the physical closure");
        capture.cache.finished_candidate(token, name, "pending");
        auto prepare_native = [&] {
            return capture.cache.try_destructive(*group, [&] {
                return capture.program.release_checkpoint(pin);
            });
        };
        require(!prepare_native().has_value() && capture.cache.waiting_for_checkpoint && capture.program.valid_checkpoint(pin),
                "capture or pause consumed its named victim before HTTP settlement");
        capture.cache.resolve_candidate(name->digest, "pending", false);
        require(prepare_native() == true && !capture.program.valid_checkpoint(pin),
                "abandoned candidate stranded an otherwise legal capture or pause");
    }

    ResumeState empty{.tokens = {9,8,7}};
    const Base input{.tokens = {9}};
    auto choices = isolated.cache.candidates(isolated.program, input, UINT32_MAX, {}, 5, 9, &empty);
    require(!choices.front().source.checkpoint && choices.front().source.remaining_work.tokens == 3,
            "empty resume discarded the generated portion of its replay ledger");
}

struct Geometry {
    unsigned slots, cohorts, states, pages, shared, demand;
};

// Run each settlement from an independently populated directory. The oracle is
// repeated normal reclaim and physical placement, not a second release formula.
bool settlement_geometry(Geometry g, bool stored) {
    Fixture f(g.slots);
    auto& p = f.program;
    auto gate = std::make_shared<CheckpointGate>("old-session");
    const Base base{{1, 2}};
    auto lineage = f.begin(base);
    for (unsigned i = 0; i != 2; ++i) {
        const auto slots = i ? g.slots / 2 : g.slots - g.slots / 2;
        auto h = p.add(i ? Key{1, 2} : Key{1}, slots ? std::vector{p.host_block(slots)} :
                       std::vector<std::size_t>{}, i ? Role::Continuation : Role::InputReplay);
        auto& c = p.contents[h.index];
        c.device_state = false;
        c.main_pages = 0;
        if (g.shared) c.shared_pages = {0};
        f.cache.publish(p, lineage, h);
    }
    f.cache.finish(p, lineage, base, f.next_order);
    f.cache.finished_candidate(lineage, gate, "old");
    f.cache.resolve_candidate(gate->digest, "old", true);
    const auto next = p.add({3}, {}, Role::Continuation);
    p.contents[next.index].device_state = false;
    p.contents[next.index].main_pages = 0;
    f.cache.finished_candidate(f.publish(next), gate, "new");
    for (unsigned i = 0; i < g.cohorts; ++i) {
        const auto h = p.add(Key(12, 10 + i), {}, Role::Continuation);
        p.contents[h.index].device_state = i < g.states;
        p.contents[h.index].main_pages = g.pages;
        p.contents[h.index].demotion_bytes = 1;
        auto keep = std::make_shared<CheckpointGate>("keep" + std::to_string(i));
        f.cache.finished_candidate(f.publish(h), keep, "stored");
        f.cache.resolve_candidate(keep->digest, "stored", true);
    }
    const auto need = p.pressure(g.demand);
    const auto epoch = gate->observed();
    const auto result = f.cache.reclaim(p, need);
    const bool deferred = result == ReclaimProgress::Deferred;
    require(f.cache.waiting_for_checkpoint == deferred && !p.demotion_submissions && p.released.empty() &&
            gate->observed() == epoch, "settlement quote modified its input or started physical work");
    f.cache.resolve_candidate(gate->digest, "new", stored);
    auto cursor = f.cache.begin_reclaim(p);
    for (unsigned i = 0; i <= g.cohorts * (1 + g.pages) && !p.assess(need.demand).ready(); ++i)
        if (f.cache.reclaim(p, need, {}, cursor) != ReclaimProgress::Changed) break;
    // The unacknowledged successor holds no resources: abandonment cannot pay.
    const bool fits = p.assess(need.demand).ready();
    if (stored) require(deferred == fits, "settlement quote disagreed with real promotion and reclaim");
    else require(!fits, "abandonment incorrectly made the stored victim available");
    return fits;
}

void shared_device_page_after_host_victim() {
    require(settlement_geometry({2, 1, 1, 0, 1, 2}, true),
            "Host victim and later release did not close the shared Device page");
}

void demand_sized_second_demotion() {
    require(settlement_geometry({3, 2, 0, 2, 0, 3}, true),
            "second two-page cohort was not resized after the first move");
}

void settlement_geometries() {
    for (unsigned slots = 1; slots <= 3; ++slots)
        for (unsigned cohorts = 1; cohorts <= 2; ++cohorts)
            for (unsigned states = 0; states <= cohorts; ++states)
                for (unsigned pages = 0; pages <= 2; ++pages)
                    for (unsigned shared : {0U, 1U})
                        for (unsigned demand = 1; demand <= states + cohorts * pages + shared; ++demand) {
                            const Geometry g{slots, cohorts, states, pages, shared, demand};
                            settlement_geometry(g, true);
                            settlement_geometry(g, false);
                        }
}

struct Verdicts final : PressureCheckpointHandler {
    std::atomic<bool> pending{true};
    std::atomic<bool> abandoned{false};
    bool allows_pressure_loss() const noexcept override { return true; }
    std::atomic<int> calls{0};
    std::counting_semaphore<> called{0}, invalid_a{0}, invalid_b{0};
    void save_before_eviction(std::span<PressureCheckpointVictim> victims) noexcept override {
        for (auto& victim : victims) {
            if (!pending || victim.session_sha256 == "a") victim.outcome = PressureCheckpointOutcome::Settled;
            if (abandoned) {
                victim.outcome = PressureCheckpointOutcome::Abandoned;
                victim.reason = DurableReason::Capacity;
            }
        }
        ++calls;
        called.release();
    }
    PressureCheckpointOutcome invalidate_saved(std::string_view digest, std::string_view tag) noexcept override {
        if (digest == "a" && tag == "one") invalid_a.release();
        if (digest == "b" && tag == "two") invalid_b.release();
        return PressureCheckpointOutcome::Pending;
    }
};
struct Evidence {
    std::atomic<bool> current{true}, valid{true};
    std::atomic<int> held{0};
    std::vector<std::string> order;
};
struct Proof : ReclaimableSessionProof {
    std::shared_ptr<Evidence> evidence;
    std::string digest;
    DurableCheckpointStats stats;
    DurableLimits bound;
    RuntimeFingerprintV2 identity;
    std::shared_ptr<const ContinuationCheckpointReader> reader() const noexcept override { return {}; }
    const DurableCheckpointStats& expected_stats() const noexcept override { return stats; }
    const DurableLimits& limits() const noexcept override { return bound; }
    const RuntimeFingerprintV2& fingerprint() const noexcept override { return identity; }
    ProofStatus attest() noexcept override { return evidence->valid ? ProofStatus::Available : ProofStatus::Rejected; }
    CurrentGenerationGuard try_guard_current() const noexcept override {
        if (digest == "b" && !evidence->current) return {};
        evidence->order.push_back(digest);
        ++evidence->held;
        return {evidence, [](const void* p) noexcept {
            --static_cast<Evidence*>(const_cast<void*>(p))->held;
        }};
    }
};

void cancelled_pressure_releases_generation() {
    struct PinnedStore final : ReclaimableSessionOracle {
        mutable std::binary_semaphore unpinned{1};
        mutable std::thread::id retired_on;
        struct Pinned final : Proof {
            explicit Pinned(const PinnedStore& store) : store(store) { store.unpinned.acquire(); }
            const PinnedStore& store;
            ~Pinned() override { store.retired_on = std::this_thread::get_id(); store.unpinned.release(); }
        };
        ProofLookup pin_recoverable(std::string_view, std::string_view) const noexcept override {
            auto proof = std::make_unique<Pinned>(*this);
            proof->evidence = std::make_shared<Evidence>();
            return {ProofStatus::Available, std::move(proof)};
        }
    };
    auto store = std::make_shared<PinnedStore>();
    std::binary_semaphore reading{0}, resume{0}, ready{0};
    CheckpointPressure pressure([&](auto&, const auto&) {
        reading.release();
        return resume.try_acquire_for(2s) ? ProofStatus::Available : ProofStatus::Rejected;
    }, [&] { ready.release(); });
    pressure.oracle(store);
    Fixture f(0);
    f.cache.pressure = &pressure;
    auto gate = std::make_shared<CheckpointGate>("a");
    auto h = f.program.add({42}, {}, Role::Continuation);
    f.cache.finished_candidate(f.publish(h), gate, "saved");
    f.cache.resolve_candidate(gate->digest, "saved", true);
    auto request = [&](unsigned id) {
        CheckpointPressure::Selection selecting(&pressure, id, CheckpointPressure::Purpose::Admission);
        auto cursor = f.cache.begin_reclaim(f.program, {}, {ReclaimPurpose::FreshAdmission, id});
        return f.cache.reclaim(f.program, f.program.pressure(1), {}, cursor);
    };
    require(request(1) == ReclaimProgress::Deferred && reading.try_acquire_for(2s),
            "saved victim was not pinned by pressure validation");
    f.cache.release_source(f.program, 1); // cancel the only waiter while the reader is live
    resume.release();
    require(store->unpinned.try_acquire_for(2s) && store->retired_on != std::this_thread::get_id() &&
            f.program.valid_checkpoint(h), "cancelled verification kept the store's only quota slot pinned");
    store->unpinned.release();

    require(request(2) == ReclaimProgress::Deferred && reading.try_acquire_for(2s) &&
            request(3) == ReclaimProgress::Deferred, "two waiters did not coalesce");
    f.cache.release_source(f.program, 2);
    resume.release();
    require(ready.try_acquire_for(2s) && !store->unpinned.try_acquire(),
            "cancelling one waiter invalidated a live decision");
    { CheckpointPressure::Selection replan(&pressure, 3, CheckpointPressure::Purpose::Admission); }
    require(store->unpinned.try_acquire_for(2s) && store->retired_on != std::this_thread::get_id(),
            "superseded ready plan did not retire its reader off-worker");
}
struct Oracle final : ReclaimableSessionOracle {
    std::shared_ptr<Evidence> evidence = std::make_shared<Evidence>();
    ProofLookup pin_recoverable(std::string_view digest, std::string_view) const noexcept override {
        auto p = std::make_unique<Proof>();
        p->evidence = evidence;
        p->digest = digest;
        return {ProofStatus::Available, std::move(p)};
    }
};

void rejected_proof_releases_quota_before_retry() {
    struct Store final : ReclaimableSessionOracle, PressureCheckpointHandler {
        bool allows_pressure_loss() const noexcept override { return false; }
        struct Reader final : Proof {
            explicit Reader(const Store& s) : store(s) { ++store.pins; }
            ~Reader() override { --store.pins; }
            const Store& store;
        };
        std::shared_ptr<Evidence> generation = std::make_shared<Evidence>();
        mutable std::atomic<unsigned> pins{0};
        std::binary_semaphore retried{0};
        bool replaced = false;
        ProofLookup pin_recoverable(std::string_view digest, std::string_view) const noexcept override {
            auto p = std::make_unique<Reader>(*this);
            p->digest = digest;
            p->evidence = generation;
            return {ProofStatus::Available, std::move(p)};
        }
        void save_before_eviction(std::span<PressureCheckpointVictim> victims) noexcept override {
            for (auto& v : victims) v.outcome = PressureCheckpointOutcome::Settled;
        }
        PressureCheckpointOutcome invalidate_saved(std::string_view digest, std::string_view) noexcept override {
            // Run the replacement synchronously: this quota cannot hold two generations.
            replaced = digest == "b" && !pins.load();
            generation->current = replaced;
            retried.release();
            return PressureCheckpointOutcome::Pending;
        }
    };
    auto store = std::make_shared<Store>();
    std::binary_semaphore ready{0};
    CheckpointPressure pressure([&](auto& proof, const auto&) {
        return static_cast<Proof&>(proof).digest == "a" || store->generation->current.load()
            ? ProofStatus::Available : ProofStatus::Rejected;
    }, [&] { ready.release(); });
    pressure.handler(store);
    pressure.oracle(store);
    CheckpointPressure::Selection selecting(&pressure, 1, CheckpointPressure::Purpose::Execution);
    const std::vector<CheckpointVictim> names{{"a","one"}, {"b","two"}};
    require(!pressure.permit(names) && ready.try_acquire_for(2s), "initial generation not verified");
    store->generation->current = false; // invalidate the second guard on an already Ready plan
    require(!pressure.permit(names) && store->retried.try_acquire_for(2s) && store->replaced,
            "quota retry ran with readers from the rejected plan");
    pressure.notified();
    for (;;) {
        auto permission = pressure.permit(names);
        if (permission) {
            require(permission.guards.size() == 2, "replacement authorized unguarded release");
            break;
        }
        require(ready.try_acquire_for(2s), "healthy replacement did not authorize the whole plan");
    }
}

void bounded_pressure_loss() {
    struct Handler final : PressureCheckpointHandler {
        bool allows_pressure_loss() const noexcept override { return true; }
        std::atomic<bool> abandoned{false};
        std::counting_semaphore<> barriers{0};
        void save_before_eviction(std::span<PressureCheckpointVictim> victims) noexcept override {
            for (auto& v : victims) {
                if (v.session_sha256 != "owner") { barriers.release(); continue; }
                v.outcome = abandoned ? PressureCheckpointOutcome::Abandoned : PressureCheckpointOutcome::Settled;
                v.reason = DurableReason::IoUnavailable;
            }
        }
        PressureCheckpointOutcome invalidate_saved(std::string_view, std::string_view) noexcept override {
            return PressureCheckpointOutcome::Settled;
        }
    };
    auto handler = std::make_shared<Handler>();
    CheckpointPressure pressure([](auto&, const auto&) { return ProofStatus::Rejected; }, [] {});
    pressure.handler(handler);
    Fixture f(0);
    f.cache.pressure = &pressure;
    auto gate = std::make_shared<CheckpointGate>("owner");
    auto publish = [&] {
        auto h = f.program.add({42}, {}, Role::Continuation);
        f.cache.finished_candidate(f.publish(h), gate, "one");
        f.cache.resolve_candidate("owner", "one", true);
        return h;
    };
    CheckpointPressure::Selection selecting(&pressure, 1, CheckpointPressure::Purpose::Admission);
    auto reclaim = [&] { return f.cache.reclaim(f.program, f.program.pressure(1)); };
    auto barrier = [&](const char* id) {
        // The single verifier cannot reach this distinct job until it has installed
        // the previous result. No timed absence or racing consultation is evidence.
        (void)pressure.permit({{id, "marker"}});
        require(handler->barriers.try_acquire_for(2s), "pressure verifier did not reach barrier");
    };
    auto h = publish();
    require(reclaim() == ReclaimProgress::Deferred, "missing initial pressure consultation");
    barrier("first");
    require(reclaim() == ReclaimProgress::Protected && f.program.valid_checkpoint(h),
            "settled refusal without a save producer deferred forever or licensed native eviction");
    handler->abandoned = true; // the provider has recorded exhaustion for this turn
    pressure.notified();
    require(reclaim() == ReclaimProgress::Deferred, "reused stale pre-abandonment result");
    barrier("second");
    require(reclaim() == ReclaimProgress::Changed && !f.program.valid_checkpoint(h),
            "bounded pressure abandonment stranded the native victim");
    handler->abandoned = false;
    auto replacement = publish();
    require(reclaim() == ReclaimProgress::Deferred, "abandonment remained latched for another decision");
    barrier("third");
    require(reclaim() == ReclaimProgress::Protected && f.program.valid_checkpoint(replacement),
            "new consultation inherited prior loss permission");
}

struct SpaceProgram : Program {
    struct PoolView { std::array<ninfer::ContextPoolUsage,1> pools; };
    PoolView physical_usage() const {
        auto used = Program::physical_usage();
        PoolView view{};
        auto& p = view.pools.front();
        p.domain = ninfer::ContextMemoryDomain::Host;
        p.live_bytes = used.occupied.host_bytes;
        p.capacity_bytes = host_capacity;
        p.assigned_free_bytes = host_capacity - p.live_bytes;
        return view;
    }
};
struct SpaceModel : Model { using Session = SpaceProgram; };
struct Bytes {
    std::size_t size;
    bool empty() const { return !size; }
    operator std::size_t() const { return size; }
};
struct SpaceWorker {
    using CheckpointCall = CheckpointMailbox::Kind;
    CheckpointPressure* pressure;
    CheckpointPressure* pressure_view() const { return pressure; }
    DurableReason checkpoint_refusal() const { return DurableReason::Cancelled; }
    template<class F>
    bool checkpoint_call(CheckpointCall, F action) { action(); return true; }
};
void export_space_guards() {
    SpaceProgram program;
    program.host_capacity = 32;
    ResourceManager<SpaceModel> cache(true, {});
    auto oracle = std::make_shared<Oracle>();
    CheckpointPressure pressure([&](auto&, const auto&) {
        if (!oracle->evidence->valid) throw std::runtime_error("victim checksum mismatch");
        return ProofStatus::Available;
    }, [] {});
    pressure.oracle(oracle);
    SpaceWorker worker{&pressure};
    auto target = std::make_shared<CheckpointGate>("a");
    auto victim = std::make_shared<CheckpointGate>("b");
    const auto shared = program.host_block(16);
    auto named = program.add({1}, {shared}, Role::Continuation);
    auto alias = program.add({2}, {shared}, Role::Continuation);
    auto own = program.add({3}, {program.host_block(16)}, Role::Continuation);
    std::uint64_t order = 0;
    for (auto h : {named,alias,own}) {
        Base input{.tokens=program.contents[h.index].tokens};
        auto sources = cache.candidates(program, input);
        const auto owner = cache.adopt(program, sources.back(), input, ++order, false);
        cache.publish(program, owner, h);
        cache.finish(program, owner, input, order);
        if (h != alias) {
            auto gate = h == own ? target : victim;
            cache.finished_candidate(owner, gate, "tag");
            cache.resolve_candidate(gate->digest, "tag", true);
        }
    }
    auto recover = [&](bool prove_named) {
        DurableExportResult result;
        checkpoint_space(worker, cache, program, *target, prove_named, {},
            [](auto&) { return Bytes{16}; }, [&] { return std::vector{own}; }, result);
        return result;
    };
    require(!recover(false).reclaim.reclaimed_host_bytes && program.released.empty(),
            "automatic save reclaimed a named physical alias");
    oracle->evidence->valid = false;
    require(recover(true).reclaim.reclaim_declined && program.released.empty(),
            "invalid unrelated bytes were charged to the healthy export");
    oracle->evidence->valid = true;
    oracle->evidence->current = false;
    require(recover(true).reclaim.reclaim_declined && program.released.empty(),
            "proof became noncurrent before commit but its alias group was released");
    oracle->evidence->current = true;
    auto r = recover(true);
    require(r.reclaim.reclaimed_owners == 1 && r.reclaim.reclaimed_cache_steps == 2 &&
            r.reclaim.reclaimed_host_bytes == 16 && r.proof_pins.size() == 1 && program.valid_checkpoint(own),
            "export reclaim lost its protected target, double-counted aliases, or dropped the proof");
}
void guarded_pressure() {
    auto handler = std::make_shared<Verdicts>();
    auto oracle = std::make_shared<Oracle>();
    std::counting_semaphore<> wake{0};
    const auto worker = std::this_thread::get_id();
    CheckpointPressure pressure([&](auto&, const auto&) {
        if (!oracle->evidence->valid) throw std::runtime_error("obsolete victim index");
        return std::this_thread::get_id() != worker ? ProofStatus::Available : ProofStatus::Rejected;
    }, [&] { wake.release(); });
    pressure.handler(handler);
    pressure.oracle(oracle);
    CheckpointPressure::Selection selecting(&pressure, 1, CheckpointPressure::Purpose::Execution);
    const std::vector<CheckpointVictim> plan{{"b","two"}, {"a","one"}};
    require(!pressure.permit(plan) && handler->called.try_acquire_for(2s), "no pressure consultation");
    require(!pressure.permit(plan) && !oracle->evidence->held, "partial settlement admitted plan");
    handler->pending = false;
    pressure.handler(handler);
    require(!pressure.permit(plan) && handler->called.try_acquire_for(2s),
            "no consultation after pressure provider change");
    require(wake.try_acquire_for(2s), "no wake after settlement");
    // Both proofs have passed byte validation; replace B before trying the guards.
    oracle->evidence->current = false;
    oracle->evidence->valid = false;
    require(!pressure.permit(plan) && !oracle->evidence->held,
            "stale second proof admitted the plan or leaked the first guard");
    require(handler->invalid_a.try_acquire_for(2s) && handler->invalid_b.try_acquire_for(2s),
            "a pending replacement masked its peer's obsolete proof");
    const int calls = handler->calls;
    for (int i = 0; i < 20; ++i) require(!pressure.permit(plan), "invalid proof was consumed");
    require(handler->calls == calls, "failed validation triggered another store consultation");
    while (wake.try_acquire()) {}
    oracle->evidence->current = true;
    oracle->evidence->valid = true;
    pressure.oracle(oracle);
    (void)pressure.permit(plan);
    require(wake.try_acquire_for(2s), "replacement proof not reconsidered");
    oracle->evidence->order.clear();
    {
        auto permission = pressure.permit(plan);
        require(permission && oracle->evidence->held == 2 &&
                oracle->evidence->order == std::vector<std::string>{"a","b"},
                "guards not held in digest order for the destructive turn");
    }
    require(!oracle->evidence->held, "plan guards leaked after release");
    Fixture f(0);
    f.cache.pressure = &pressure;
    for (auto id : {0U, 1U}) {
        auto h = f.program.add({10+id}, {}, Role::Continuation);
        auto gate = std::make_shared<CheckpointGate>(id ? "b" : "a");
        auto tag = id ? "two" : "one";
        f.cache.finished_candidate(f.publish(h), gate, tag);
        f.cache.resolve_candidate(gate->digest, tag, true);
    }
    auto demand = f.program.pressure(f.program.physical_usage().occupied.device_bytes);
    require(f.cache.reclaim(f.program, demand) == ReclaimProgress::Deferred && f.program.released.empty(),
            "multi-owner native release proceeded on a consumed answer");
    require(wake.try_acquire_for(2s), "second complete native plan not validated");
    require(f.cache.reclaim(f.program, demand) == ReclaimProgress::Changed &&
            f.program.released.size() == 2 && !oracle->evidence->held,
            "verified whole-plan release reconsulted peers or leaked current-generation guards");
    pressure.oracle({});
    handler->abandoned = true;
    require(!pressure.permit(plan) && wake.try_acquire_for(2s) && pressure.permit(plan),
            "acknowledged K7 loss stranded the pressure plan");
    std::vector<std::unique_ptr<ReclaimableSessionProof>> proofs;
    require(!pressure.prove(plan, {}, proofs), "terminal pressure loss authorized unrelated export reclaim");
    pressure.handler({});
    require(pressure.permit(plan).access == CheckpointAccess::Protected,
            "a detached verifier deferred a protected plan");
    oracle->evidence->valid = false;
    pressure.oracle(oracle);
    require(pressure.permit(plan).access == CheckpointAccess::Pending && wake.try_acquire_for(2s) &&
            pressure.permit(plan).access == CheckpointAccess::Protected,
            "an unsuccessful oracle-only consultation deferred without a save producer");
    oracle->evidence->valid = true;
    oracle->evidence->current = false;
    pressure.notified();
    require(!pressure.permit(plan) && wake.try_acquire_for(2s) &&
            !pressure.permit(plan) && wake.try_acquire_for(2s), "guard failure got no off-worker recheck");
    const auto busy = pressure.permit(plan);
    require(busy.access == CheckpointAccess::Protected && busy.denied.empty() &&
            busy.unavailable.size() == 1 && busy.unavailable[0].digest == "b" && !oracle->evidence->held,
            "second guard failure denied an endpoint, leaked a guard or invented a producer");
    oracle->evidence->current = true;
    pressure.notified();
    require(!pressure.permit(plan) && wake.try_acquire_for(2s) && pressure.permit(plan).guards.size() == 2,
            "ordinary wake did not recover a temporarily frozen current generation");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2) {
            const std::string_view name = argv[1];
            if (name == "stopped_boundary_refuses_commit") stopped_boundary_refuses_commit();
            else if (name == "busy_borrow_yields_to_compute") busy_borrow_yields_to_compute();
            else if (name == "cancelled_pressure_releases_generation") cancelled_pressure_releases_generation();
            else if (name == "publication_deadline_releases_credit") publication_deadline_releases_credit();
            else if (name == "bounded_pressure_loss") bounded_pressure_loss();
            else if (name == "shared_device_page_after_host_victim") shared_device_page_after_host_victim();
            else if (name == "demand_sized_second_demotion") demand_sized_second_demotion();
            else if (name == "settlement_geometries") settlement_geometries();
            else if (name == "rejected_proof_releases_quota_before_retry") rejected_proof_releases_quota_before_retry();
            else throw std::invalid_argument("unknown checkpoint case");
        } else {
            held_prepare_and_drain(); replace_while_retiring(); spare_admission(); stored_lineage_and_restore();
            destructive_plans(); guarded_pressure(); export_space_guards();
        }
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
