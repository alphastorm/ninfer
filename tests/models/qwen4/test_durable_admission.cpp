#include "test_durable_files.h"
#include "fixtures/durable/file_faults.h"
#include "fixtures/durable/saturated_reads.h"
#include "models/common/qwen/frontend/test_access.h"
#include "models/qwen4/runtime_types.h"
#include "models/qwen4/session/session.h"
#include "models/qwen4/session/durable_layout.h"
#include "models/qwen4/session/durable_transfer.h"
#include "runtime/engine/context_cache/resource_manager.h"
#include "runtime/engine/engine_core.h"
#include "runtime/engine/scheduler.h"
#include "serve/session_checkpoint_service.h"
#include "text/tokenizer.h"

#include <future>
#include <latch>
#include <numeric>
#include <semaphore>
#include <set>

namespace ninfer::runtime {
// Execute real scheduler passes on the worker, with verifier and response events
// delivered between passes rather than racing the worker against a wall clock.
struct AdmissionTestAccess {
    static auto& catalog(auto& core) { return core.resources_; }
    static void next_request(auto& core) {
        core.next_request_id_ = 100;
        core.next_publication_order_ = 1000;
    }
    static bool scan(auto& core) {
        ++core.admission_generation_;
        core.scheduler_.begin_admission_scan();
        (void)core.try_admit_one(false);
        return core.materializing_.has_value();
    }
    static void clear_wake(auto& core) { (void)core.consume_admission_check(); }
    static void expire_pending(auto& core) { (void)core.expire_pending_requests(); }
    static void retire_context(auto& core) {
        auto boundary = core.begin_host_phase();
        while (core.instance_.session->has_context_operation()) (void)core.poll_execution(boundary);
    }
    static bool start_prefill(auto& core) { return core.schedule_prefill(); }
    static bool poll_once_to_idle(auto& core) {
        auto boundary = core.begin_host_phase();
        return core.poll_execution(boundary) && !core.execution_outstanding();
    }
    static void prefill_residents(auto& core) {
        auto boundary = core.begin_host_phase();
        for (unsigned i = 0; i < 2; ++i) {
            if (!scan(core)) throw std::runtime_error("resident admission did not start");
            while (core.materializing_) (void)core.poll_execution(boundary);
            if (!core.schedule_prefill()) throw std::runtime_error("resident prefill did not start");
            while (core.compute_pending()) (void)core.poll_execution(boundary);
            if (!core.slots_[i]->is_decode_ready()) throw std::runtime_error("resident not decode-ready");
        }
    }
    static void install(auto& core, std::unique_ptr<CheckpointPressure> pressure) {
        core.checkpoint_pressure_ = std::move(pressure);
        core.resources_.pressure = core.checkpoint_pressure_.get();
    }
    static void reserve_decode(auto& core) {
        (void)core.reserve_resident_unit(0, core.execution_unit(*core.slots_[0]), true);
    }
    static bool paused_other(auto& core) {
        return core.slots_[1] && core.slots_[1]->model_state == EngineRequestState::Pausing;
    }
};
}

namespace {
using namespace ninfer;
using namespace ninfer::test::durable;
namespace q4 = models::qwen4;
namespace ctx = models::context;
namespace codec = ctx::durable;
namespace disk = ::durable_test;
namespace sv = ninfer::serve;
using Kind = q4::ExecutionUnitKind;
using Memory = ctx::ContextMemory;
constexpr unsigned state_bytes = 256, page_bytes = 1024, arena = 10 * page_bytes;
constexpr DurableLimits limits{.staging_bytes = 23};

struct Rank : q4::DurableRank {
    std::array<std::vector<std::byte>, 2> memory;
    struct Barrier {
        std::latch accepted{1}, resume{1};
        bool entered = false; // only the transfer thread enters
        void enter() {
            if (std::exchange(entered, true)) return;
            accepted.count_down();
            resume.wait();
        }
    };
    Barrier* barrier = nullptr;
    explicit Rank(unsigned bytes = arena) : memory{std::vector<std::byte>(bytes), std::vector<std::byte>(bytes)} {
        for (auto& bank : memory)
            for (std::size_t i = 0; i < bank.size(); ++i)
                bank[i] = std::byte((i * 11 + i / state_bytes) % 251);
    }
    struct Transfer : q4::DurableTransfer {
        explicit Transfer(Rank& rank) : rank(rank) {}
        Rank& rank;
        std::array<std::byte, 23> staging;
        std::span<std::byte> window() noexcept override { return staging; }
        std::span<std::byte> record(ctx::ContextRecordBinding b) {
            if (rank.barrier) rank.barrier->enter();
            return std::span(rank.memory.at(static_cast<unsigned>(b.domain.memory))).subspan(b.offset,b.bytes);
        }
        std::span<std::byte> host_destination(ctx::ContextRecordBinding b) override {
            require(b.domain.memory == Memory::Host, "import destination is not Host");
            return record(b);
        }
        void read(ctx::ContextRecordBinding b, std::uint64_t pos, std::span<std::byte> dst) override {
            std::ranges::copy(record(b).subspan(pos,dst.size()), dst.begin());
        }
    };
    std::unique_ptr<q4::DurableTransfer> borrow(std::size_t) override { return std::make_unique<Transfer>(*this); }
};

q4::SessionPlan plan(const q4::WorkContract& spec, const std::shared_ptr<Rank>& rank, unsigned states,
                     unsigned host_bytes = arena, bool draft = false, unsigned device_bytes = arena) {
    auto layout = std::make_shared<DurableNativeLayout>();
    layout->continuation_codec = "qwen4-checkpoint-set/1";
    layout->state_bytes = state_bytes;
    layout->state_alignment = 16;
    layout->state_fields = {{"sample_hidden", "bf16", {4,1,1,1}, 1, 0, 16, 8, 16}};
    if (draft) {
        layout->draft_ring.push_back({4,4,1,1,2,"bf16",16,32});
        layout->state_fields.push_back({"draft_key","bf16",{2,4,1,1},1,16,16,16,16});
        layout->state_fields.push_back({"draft_value","fp16",{2,4,1,1},1,32,16,16,16});
    }
    layout->pools = {{.pool_id=0,.name="main",.storage_type="bf16",.layers=1,.tokens_per_page=64,
        .kv_heads=1,.head_dim=1,.page_bytes=page_bytes,.host_serialization_stride=page_bytes,.alignment=16,
        .planes={{"key",0,"bf16",1,1,1,0,2,128,16}, {"value",0,"bf16",1,1,1,128,2,128,16},
                 {"index_key",0,"bf16",1,1,4,256,2,32,16}}}};
    codec::finalize_layout(*layout);
    q4::SessionPlan result{spec.shape, spec.batches};
    result.context = {.ranks={{0,device_bytes,host_bytes}}, .state={states,{{0,{{0,state_bytes,16}}}}},
                      .pools={{0,std::max(64U,states+2),std::max(32U,states+2),6,2,{{0,{page_bytes,16}}}}},
                      .metadata_budget_bytes=8<<20};
    result.checkpoint_layout=std::move(layout);
    result.checkpoint_rank=rank;
    return result;
}

models::qwen::PreparedPrompt prepared(std::vector<TokenId> ids, bool reusable = true) {
    models::qwen::PreparedPromptData p;
    const auto n = ids.size();
    p.token_ids = std::move(ids);
    p.token_types.resize(n);
    p.positions.resize(3*n);
    for (unsigned axis=0;axis<3;++axis) std::iota(p.positions.begin()+axis*n,p.positions.begin()+(axis+1)*n,0);
    p.identity.reusable = reusable;
    return models::qwen::FrontendTestAccess::from_data(std::move(p));
}

template<class Event> Event next(q4::Session& session) {
    for (int i=0; i<32; ++i)
        if (auto event=session.poll())
            if (auto* result=std::get_if<Event>(&event->result)) return std::move(*result);
    throw std::runtime_error("Session event missing");
}
struct Fixture {
    std::shared_ptr<Rank> rank;
    q4::SessionPlan options;
    q4::Session s;
    fs::path root;
    Fixture(const char* root, std::shared_ptr<const q4::ModelDefinition> model, const q4::WorkContract& spec,
            runtime::Executor<q4::ExecutionTypes>& executor, unsigned states = 32, unsigned host_bytes = arena,
            bool draft = false, unsigned device_bytes = arena)
        : rank(std::make_shared<Rank>(std::max({arena, host_bytes, device_bytes}))),
          options(plan(spec,rank,states,host_bytes,draft,device_bytes)),
          s(q4::prepare_session(std::move(model),options),executor), root(root) {}
    q4::RequestBasePlan prompt(unsigned count, TokenId token, unsigned output = 1) {
        return s.plan_request(prepared(std::vector<TokenId>(count,token)),
                              {.requested_output_tokens=output,.allow_prefix_reuse=true});
    }
    q4::SequenceHandle bind(unsigned n, TokenId token, unsigned lane, std::optional<q4::CheckpointHandle> from={},
                            unsigned output = 1) {
        auto base=prompt(n,token,output);
        auto source=s.inspect_source(base,from);
        require(source && s.start_binding(base,{lane},*source,nullptr,Kind::Prefill,n),"could not bind");
        return *next<q4::ContextProgress>(s).sequence;
    }
    void grant(q4::SequenceHandle seq,unsigned n) {
        q4::ExecutionUnit unit{seq,Kind::Prefill,n};
        require(bool(s.reserve_units({&unit,1})),"prefill grant refused");
    }
    q4::CheckpointHandle finish(q4::SequenceHandle seq) {
        require(s.start_prefill(seq).has_value(),"prefill did not submit");
        auto progress=next<q4::PrefillProgress>(s);
        const runtime::CommitDecision decision{1,true};
        (void)s.commit(std::move(progress.pending.value()),{&decision,1});
        (void)next<runtime::ExecutionComplete>(s);
        const auto point=s.finish(seq).checkpoint.value();
        while(s.has_context_operation()) (void)s.poll();
        return point;
    }
    q4::CheckpointHandle seed(TokenId token) {
        auto seq=bind(3,token,0);
        grant(seq,3);
        return finish(seq);
    }
    q4::CheckpointExport lease(q4::CheckpointHandle point, Memory route=Memory::Device) {
        return s.prepare_checkpoint_export({&point,1},limits,route);
    }
    DurableCheckpointSet save(q4::CheckpointHandle point) {
        Writer out(root);
        lease(point).write(out);
        return codec::read_index(Reader(root),limits);
    }
    void during_io(auto io, auto worker) {
        Rank::Barrier barrier;
        rank->barrier = &barrier;
        auto done = std::async(std::launch::async, io);
        barrier.accepted.wait();
        try { worker(); }
        catch (...) { barrier.resume.count_down(); done.wait(); rank->barrier = nullptr; throw; }
        barrier.resume.count_down();
        done.get();
        rank->barrier = nullptr;
    }
};

using Cache = runtime::ResourceManager<q4::RuntimeTypes>;
enum class BindOutcome { Bound, Deferred, Refused };

// Advance only through actual native reclaim and start_binding. Retry alone is not placement.
BindOutcome bind_after_reclaim(Fixture& f, Cache& cache, Cache::ReclaimCursor& cursor,
                               const q4::RequestBasePlan& base, std::optional<q4::CheckpointHandle> from,
                               unsigned& moves) {
    const auto excluded = from ? std::span(&*from, 1) : std::span<q4::CheckpointHandle>{};
    const auto n = base.summary().prompt_tokens;
    for (unsigned step = 0; step < 20; ++step) {
        constexpr unsigned request = 100;
        auto choices = cache.candidates(f.s, base, UINT32_MAX, {}, request);
        auto choice = std::ranges::find_if(choices, [&](const auto& c) { return c.source.checkpoint == from; });
        require(choice != choices.end() && cache.prepare_source(f.s, base, *choice, request),
                "binding lost its selected source");
        auto placed = f.s.start_binding(base, {0}, choice->source, nullptr, Kind::Prefill, n);
        const auto published = [&] {
            cache.binding_started(request, placed.retired_points, placed.consumed_source);
            auto progress = next<q4::ContextProgress>(f.s);
            while (!progress.complete) progress = next<q4::ContextProgress>(f.s);
            require(progress.published && progress.sequence, "native bind did not publish");
            return BindOutcome::Bound;
        };
        if (placed) return published();
        const auto revision = f.s.residency_revision();
        const auto catalog = f.s.checkpoint_catalog_revision();
        cache.retain_source(f.s, request, *choice);
        auto result = cache.reclaim(f.s, placed.assessment, excluded, cursor, 1, {[&](const auto& view, const auto& settlement) {
            return cache.assess_settled_binding(view, settlement, base, *choice, cursor.rights, nullptr,
                [&](const auto& source) { return view.assess_binding(base, {0}, source, nullptr, Kind::Prefill, n); });
        }});
        if (result == runtime::ReclaimProgress::Transferring) ++moves;
        if (result == runtime::ReclaimProgress::Transferring || result == runtime::ReclaimProgress::Changed ||
            result == runtime::ReclaimProgress::Retry) {
            while (f.s.has_context_operation()) (void)f.s.poll();
            continue;
        }
        require(revision == f.s.residency_revision() && catalog == f.s.checkpoint_catalog_revision(),
                "settlement quote changed native ownership");
        if (result != runtime::ReclaimProgress::Deferred) {
            auto transfer = *choice;
            if (cache.prepare_source(f.s, base, transfer, request, cursor.rights) &&
                (transfer.source.consume_source != choice->source.consume_source ||
                 transfer.source.retired_points != choice->source.retired_points)) {
                placed = f.s.start_binding(base, {0}, transfer.source, nullptr, Kind::Prefill, n);
                if (placed) return published();
            }
        }
        return result == runtime::ReclaimProgress::Deferred ? BindOutcome::Deferred : BindOutcome::Refused;
    }
    throw std::runtime_error("reclaim did not terminate on bounded native geometry");
}

// A Host State victim shares its last Device page with an unrelated stored shallow
// prefix. Only a State slot can move; the selected prefix (or a root) must really bind.
void shared_tail_geometry(const char* root, std::shared_ptr<const q4::ModelDefinition> model,
    const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor,
    unsigned frontier, unsigned request_tokens, bool reuse) {
    const unsigned pages = (frontier + 63) / 64;
    bool deferred = false, possible = false;
    for (bool stored : {false, true}) {
        Fixture f(root, model, spec, executor, 32, page_bytes, false, (5 + pages) * page_bytes);
        Cache cache(true, {.prefill = {.token_ns_q32 = runtime::kContextCostQ32One}});
        auto lineage = std::make_shared<runtime::CheckpointGate>("lineage");
        unsigned order = 0;
        auto publish = [&](auto h, unsigned n, TokenId token, auto gate, const char* tag, bool store) {
            auto base = f.prompt(n, token);
            auto owner = cache.adopt(f.s, cache.candidates(f.s, base).back(), base, ++order, false);
            cache.publish(f.s, owner, h);
            cache.finish(f.s, owner, base, order);
            cache.finished_candidate(owner, gate, tag);
            if (store) cache.resolve_candidate(gate->digest, tag, true);
        };
        auto host_state = [&](auto h) {
            q4::ContextDemand state;
            state.add_state({.count = 1});
            auto moves = f.s.plan_reclaim({&h, 1}, {}, state).demotions;
            require(moves.size() == 1 && moves.front().host_bytes == state_bytes &&
                    f.s.start_demote(moves.front()) == runtime::ContextStart::Started,
                    "could not seed Host-only State");
            while (f.s.has_context_operation()) (void)f.s.poll();
        };
        auto extend = [&](unsigned n, TokenId token, std::optional<q4::CheckpointHandle> source = {}) {
            auto seq = f.bind(n, token, 0, source);
            f.grant(seq, n - (source ? f.s.checkpoint_metadata(*source).frontier : 0));
            return f.finish(seq);
        };
        for (unsigned i = 0; i < 3; ++i) host_state(f.seed(30 + i));
        auto shallow = extend(frontier, 71);
        auto deep = extend(frontier + 1, 71, shallow);
        host_state(deep); // fourth and last Host State destination
        publish(shallow, frontier, 71, std::make_shared<runtime::CheckpointGate>("shallow"), "keep", true);
        publish(deep, frontier + 1, 71, lineage, "old", true);

        // This family occupies the three other Device State slots. Its KV is shared
        // with a holder outside reclaim; neither settlement can free that page.
        auto sibling = f.seed(73);
        auto mover = extend(4, 73, sibling);
        auto successor = extend(5, 73, mover);
        publish(mover, 4, 73, std::make_shared<runtime::CheckpointGate>("mover"), "keep", true);
        publish(successor, 5, 73, lineage, "new", false);

        std::vector<TokenId> ids(request_tokens, 71);
        ids[frontier] = 72; // the deeper checkpoint is not a matching source
        auto base = f.s.plan_request(prepared(std::move(ids)),
            {.requested_output_tokens = 1, .allow_prefix_reuse = true});
        auto from = reuse ? std::optional(shallow) : std::nullopt;
        auto cursor = cache.begin_reclaim(f.s, {}, {runtime::ReclaimPurpose::FreshAdmission, 100});
        unsigned moves = 0;
        auto quote = bind_after_reclaim(f, cache, cursor, base, from, moves);
        require(quote != BindOutcome::Bound && !moves && f.s.valid_checkpoint(deep),
                "quote spent a protected Host victim");
        if (stored) require(deferred == (quote == BindOutcome::Deferred), "nondeterministic tail quote");
        deferred = quote == BindOutcome::Deferred;
        cache.resolve_candidate(lineage->digest, "new", stored);
        auto bound = bind_after_reclaim(f, cache, cursor, base, from, moves) == BindOutcome::Bound;
        possible |= bound;
        require(f.s.valid_checkpoint(shallow), "root fallback consumed the stored shallow holder");
        const bool tail_fits = stored && reuse && request_tokens <= 64 * pages;
        require(bound == tail_fits, "unexpected real placement with a shared tail");
        if (bound) require(moves == 1 && !f.s.valid_checkpoint(deep) && !f.s.checkpoint_state_on_device(mover),
                           "bind bypassed the state-only move and Host retirement");
    }
    require(deferred == possible, "shared-tail quote disagreed with real settlement and bind");
}

void publish_endpoint(Fixture& f, Cache& cache, std::initializer_list<q4::CheckpointHandle> points,
                      const q4::RequestBasePlan& base, unsigned order,
                      const std::shared_ptr<runtime::CheckpointGate>& gate, const char* tag, bool stored) {
    const auto owner = cache.adopt(f.s, cache.candidates(f.s, base).back(), base, order, false);
    for (auto point : points) cache.publish(f.s, owner, point);
    cache.finish(f.s, owner, base, order);
    cache.finished_candidate(owner, gate, tag);
    if (stored) cache.resolve_candidate(gate->digest, tag, true);
}

// The stored response owns the InputReplay and its longer sibling. An independent
// shallow snapshot pins the same partial KV page (but owns a different State).
void takeover_geometry(const char* root, std::shared_ptr<const q4::ModelDefinition> model,
    const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor,
    unsigned frontier, bool same_gate, bool stored, unsigned sibling_waiter = 0) {
    const auto pages = (frontier + 63) / 64;
    Fixture f(root, model, spec, executor, 32, 0, false, (pages + 3) * page_bytes);
    Cache cache(true, {.prefill = {.token_ns_q32 = runtime::kContextCostQ32One}});
    auto lineage = std::make_shared<runtime::CheckpointGate>("lineage");
    auto holder = std::make_shared<runtime::CheckpointGate>("holder");
    auto branch = f.bind(frontier - 1, 71, 0);
    f.grant(branch, frontier - 1);
    const auto shallow = f.finish(branch);
    branch = f.bind(frontier, 71, 0, shallow);
    f.grant(branch, 1);
    auto capture = f.s.prepare_capture(branch);
    require(capture && capture->reserved && f.s.start_prefill(branch), "could not reserve input capture");
    require(next<q4::PrefillProgress>(f.s).rows.at(0).capture_ready &&
            f.s.start_capture(branch) == runtime::ContextStart::Started, "input capture was not submitted");
    auto captured = next<q4::ContextProgress>(f.s);
    while (!captured.complete) captured = next<q4::ContextProgress>(f.s);
    const auto input = captured.captured_checkpoints.at(0);
    require(f.s.checkpoint_metadata(input).role == runtime::CheckpointRole::InputReplay,
            "waiting source is not an InputReplay");
    require(f.s.abort(branch).status == runtime::ConsumeStatus::Consumed, "capture writer did not retire");
    auto fork = f.bind(frontier + 1, 71, 0, input);
    f.grant(fork, 1);
    const auto deep = f.finish(fork);
    publish_endpoint(f, cache, {shallow}, f.prompt(frontier - 1, 71), 1, holder, "keep", true);
    publish_endpoint(f, cache, {input, deep}, f.prompt(frontier + 1, 71), 2, lineage, "old", true);

    // Neither abandoning the successor nor reclaiming the old family can supply
    // a KV block to root fallback: an unrelated checkpoint retains each page.
    const auto other = f.seed(73);
    // Seven States in two four-slot blocks. Even erasing both old points
    // cannot empty or compact away a whole State block for a root's KV.
    auto successor = other;
    for (unsigned n : {4U, 5U, 6U}) {
        fork = f.bind(n, 73, 0, successor);
        f.grant(fork, 1);
        successor = f.finish(fork);
    }
    auto replacement = same_gate ? lineage : std::make_shared<runtime::CheckpointGate>("unrelated");
    publish_endpoint(f, cache, {successor}, f.prompt(6, 73), 3, replacement, "new", false);

    std::vector<TokenId> ids(frontier, 71);
    ids.push_back(72);
    auto base = f.s.plan_request(prepared(std::move(ids)), {.requested_output_tokens = 1, .allow_prefix_reuse = true});
    if (sibling_waiter) {
        auto longer = f.prompt(frontier + 2, 71);
        auto choices = cache.candidates(f.s, longer, UINT32_MAX, {}, sibling_waiter);
        auto choice = std::ranges::find_if(choices, [&](const auto& c) { return c.source.checkpoint == deep; });
        require(choice != choices.end() && cache.prepare_source(f.s, longer, *choice, sibling_waiter),
                "missing sibling waiter");
        cache.retain_source(f.s, sibling_waiter, *choice);
    }
    // An untouched projection gives exactly the live Move/Fork and retirement
    // rights for either grant. Neither inspection changes the stored names.
    for (bool consume : {false, true}) {
        auto live = f.s.inspect_source(base, input, consume, {&input, 1}, {&deep, 1});
        auto projected = f.s.project_reclaim().inspect_source(base, input, consume, {&input, 1}, {&deep, 1}, {}, nullptr);
        require(live && projected && live->consume_source == consume && projected->consume_source == consume &&
                live->retired_points == std::vector{deep} && projected->retired_points == live->retired_points &&
                projected->private_points == live->private_points, "empty projection changed native source inspection");
    }
    unsigned moves = 0;
    auto cursor = cache.begin_reclaim(f.s, {}, {runtime::ReclaimPurpose::FreshAdmission, 100});
    auto quote = bind_after_reclaim(f, cache, cursor, base, input, moves);
    const bool promotable = same_gate && (!sibling_waiter || sibling_waiter > 100);
    require(quote == (promotable ? BindOutcome::Deferred : BindOutcome::Refused) && !moves &&
            (!sibling_waiter || cache.retained_source(sibling_waiter)) &&
            f.s.valid_checkpoint(input) && f.s.valid_checkpoint(deep) && lineage->tag == "old",
            "takeover quote missed or spent the same-gate promotion");
    cache.resolve_candidate(replacement->digest, "new", stored);
    auto actual = bind_after_reclaim(f, cache, cursor, base, input, moves);
    const bool bound = promotable && stored;
    require(actual == (bound ? BindOutcome::Bound : BindOutcome::Refused) && !moves &&
            f.s.valid_checkpoint(input) != bound && f.s.valid_checkpoint(deep) != bound &&
            f.s.valid_checkpoint(shallow) && f.s.valid_checkpoint(other) && (!stored || f.s.valid_checkpoint(successor)) &&
            (!sibling_waiter || (bool(cache.retained_source(sibling_waiter)) != bound &&
                                 bool(cache.source_revocations(sibling_waiter)) == bound)),
            "live takeover did not Move the shallow source and retire only its longer sibling");
}

enum class Peer { None, Exact, Pending, Denied, Unnamed };

// The verifier can open only B's checkpoint bytes. Count worker guard acquisitions:
// replanning A+B after A is denied must not consume the generation for B.
struct PeerStore : ReclaimableSessionOracle {
    fs::path root;
    bool old = false;
    std::shared_ptr<unsigned> guards = std::make_shared<unsigned>(0);
    struct Proof : ReclaimableSessionProof {
        std::shared_ptr<const Reader> bytes;
        std::shared_ptr<unsigned> guards;
        DurableCheckpointStats stats;
        RuntimeFingerprintV2 identity;
        const DurableCheckpointStats& expected_stats() const noexcept override { return stats; }
        const RuntimeFingerprintV2& fingerprint() const noexcept override { return identity; }
        const DurableLimits& limits() const noexcept override { return ::limits; }
        std::shared_ptr<const ContinuationCheckpointReader> reader() const noexcept override { return bytes; }
        ProofStatus attest() noexcept override { return bytes->verify_complete() ? ProofStatus::Available : ProofStatus::Rejected; }
        CurrentGenerationGuard try_guard_current() const noexcept override {
            ++*guards;
            return {bytes, [](const void*) noexcept {}};
        }
    };
    ProofLookup pin_recoverable(std::string_view digest, std::string_view tag) const noexcept override {
        if (root.empty() || (old ? digest != "lineage" || tag != "old" : digest != "peer" || tag != "saved")) return {};
        auto proof = std::make_unique<Proof>();
        proof->bytes = std::make_shared<Reader>(root);
        proof->guards = guards;
        return {ProofStatus::Available, std::move(proof)};
    }
};

void pressure_geometry(const char* root, std::shared_ptr<const q4::ModelDefinition> model,
    const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor,
    unsigned old_pages, bool same_gate, bool stored, Peer peer = Peer::None, bool unreadable = false) {
    const unsigned peer_pages = peer == Peer::None ? 0 : peer == Peer::Unnamed ? old_pages : 2;
    Fixture f(root, model, spec, executor, 32, 2 * page_bytes, false,
              (old_pages + peer_pages + 1 + bool(peer_pages)) * page_bytes);
    Cache cache(true, {.prefill = {.token_ns_q32 = runtime::kContextCostQ32One}});
    auto lineage = std::make_shared<runtime::CheckpointGate>("lineage");
    auto replacement = same_gate ? lineage : std::make_shared<runtime::CheckpointGate>("unrelated");
    if (peer_pages) {
        // A non-catalog holder keeps the Host State block assigned. Even if C
        // is evicted, only one Host KV block can be used for demotion.
        auto anchor = f.seed(81);
        q4::ContextDemand state;
        state.add_state({.count = 1});
        auto moves = f.s.plan_reclaim({&anchor, 1}, {}, state).demotions;
        require(moves.size() == 1 && moves.front().host_bytes == state_bytes &&
                f.s.start_demote(moves.front()) == runtime::ContextStart::Started,
                "could not place the fixed Host State");
        while (f.s.has_context_operation()) (void)f.s.poll();
    }
    const auto newer = f.seed(73);
    q4::ContextDemand all;
    all.add_history(0, old_pages, Memory::Device, {}, 0);
    for (;;) {
        auto plans = f.s.plan_reclaim({&newer, 1}, {}, all);
        if (plans.demotions.empty()) break;
        require(f.s.start_demote(plans.demotions.front()) == runtime::ContextStart::Started,
                "could not place successor on Host");
        while (f.s.has_context_operation()) (void)f.s.poll();
    }
    require(!f.s.checkpoint_state_on_device(newer), "successor still owns Device State");
    const unsigned n = 64 * old_pages - 1;
    const auto seq = f.bind(n, 71, 0);
    f.grant(seq, n);
    const auto old = f.finish(seq);
    publish_endpoint(f, cache, {old}, f.prompt(n, 71), 1, lineage, "old", true);
    auto store = std::make_shared<PeerStore>();
    if (unreadable) {
        store->old = true;
        std::ranges::fill(f.rank->memory[0], std::byte{});
        (void)f.save(old);
        store->root = f.root;
    }
    std::optional<q4::CheckpointHandle> b;
    if (peer_pages) {
        auto length = 64 * peer_pages - 1;
        auto row = f.bind(length, 79, 0);
        f.grant(row, length);
        b = f.finish(row);
        auto gate = peer == Peer::Unnamed ? nullptr : std::make_shared<runtime::CheckpointGate>("peer");
        publish_endpoint(f, cache, {*b}, f.prompt(length, 79), 2, gate, "saved", bool(gate));
        if (peer == Peer::Exact || peer == Peer::Pending) {
            std::ranges::fill(f.rank->memory[0], std::byte{});
            (void)f.save(*b);
            store->root = f.root;
        }
    }
    publish_endpoint(f, cache, {newer}, f.prompt(3, 73), 3, replacement, "new", false);

    struct OverQuota final : runtime::PressureCheckpointHandler {
        std::atomic<bool> peer_pending = false;
        bool allows_pressure_loss() const noexcept override { return false; }
        void save_before_eviction(std::span<runtime::PressureCheckpointVictim> victims) noexcept override {
            for (auto& v : victims) {
                if (peer_pending && v.session_sha256 == "peer") continue;
                v.outcome = runtime::PressureCheckpointOutcome::Settled;
                v.reason = DurableReason::Quota;
            }
        }
        runtime::PressureCheckpointOutcome invalidate_saved(std::string_view, std::string_view) noexcept override {
            return runtime::PressureCheckpointOutcome::Settled;
        }
    };
    std::binary_semaphore settled{0};
    runtime::CheckpointPressure pressure([&](auto& proof, const auto& bound) {
        if (unreadable) throw std::system_error(EAGAIN, std::generic_category());
        auto reader = proof.reader();
        auto set = codec::read_index(*reader, bound);
        f.s.validate_checkpoint_import(set, *reader, bound);
        return ProofStatus::Available;
    }, [&] { settled.release(); });
    auto handler = std::make_shared<OverQuota>();
    handler->peer_pending = peer == Peer::Pending;
    pressure.handler(handler);
    pressure.oracle(store);
    cache.pressure = &pressure;
    runtime::CheckpointPressure::Selection selection(&pressure, 100, runtime::CheckpointPressure::Purpose::Admission);
    auto base = f.prompt(peer == Peer::Unnamed ? n : n + 64 * peer_pages, 77);
    unsigned moves = 0;
    auto cursor = cache.begin_reclaim(f.s, {}, {runtime::ReclaimPurpose::FreshAdmission, 100});
    // Make the first permission necessary. Returning the peer's reader later
    // exposes it as a live alternative while A's terminal result is outstanding.
    std::optional<q4::CheckpointExport> hold_peer;
    if (peer == Peer::Unnamed) hold_peer.emplace(f.lease(*b));
    require(bind_after_reclaim(f, cache, cursor, base, {}, moves) == BindOutcome::Deferred &&
            settled.try_acquire_for(std::chrono::seconds(3)), "live closure never reached its verifier");
    std::vector<q4::CheckpointHandle> closure{old};
    if (b && peer != Peer::Unnamed) closure.push_back(*b);
    if (unreadable)
        require(cache.permit(closure).access == runtime::CheckpointAccess::Pending &&
                settled.try_acquire_for(std::chrono::seconds(3)), "reader did not get its bounded recheck");
    require(cache.permit(closure).access == runtime::CheckpointAccess::Protected,
            "test did not reach the terminal pressure verdict on the selected closure");
    hold_peer.reset();
    auto quote = bind_after_reclaim(f, cache, cursor, base, {}, moves);
    if (peer == Peer::Unnamed) {
        require(quote == BindOutcome::Bound && !moves && !f.s.valid_checkpoint(*b) &&
                f.s.valid_checkpoint(old) && f.s.valid_checkpoint(newer) && lineage->tag == "old",
                "unrelated Host settlement delayed the independent live root");
        cache.resolve_candidate(replacement->digest, "new", stored);
        return;
    }
    const bool promotable = same_gate && peer != Peer::Denied;
    require(quote == (promotable ? BindOutcome::Deferred : BindOutcome::Refused) && !moves &&
            !*store->guards && (!b || f.s.valid_checkpoint(*b)) &&
            f.s.valid_checkpoint(old) && f.s.valid_checkpoint(newer) && lineage->tag == "old" &&
            cache.permit(closure).access == runtime::CheckpointAccess::Protected,
            "terminal pressure denial either granted loss or hid viable settlement");
    cache.resolve_candidate(replacement->digest, "new", stored);
    auto actual = bind_after_reclaim(f, cache, cursor, base, {}, moves);
    const bool bound = promotable && stored;
    if (same_gate && stored && b) {
        require(actual == BindOutcome::Deferred && !*store->guards &&
                f.s.valid_checkpoint(old) && f.s.valid_checkpoint(*b),
                "promotion consumed B without checking the new live closure");
        if (peer == Peer::Pending) {
            // Drain the pending B-only consultation before changing its answer.
            (void)pressure.permit({{"barrier", "marker"}});
            require(settled.try_acquire_for(std::chrono::seconds(3)), "B-only consultation did not finish");
            handler->peer_pending = false;
            pressure.notified();
            (void)cache.permit({&*b, 1});
        }
        require(settled.try_acquire_for(std::chrono::seconds(3)), "B did not produce independent coverage");
        actual = bind_after_reclaim(f, cache, cursor, base, {}, moves);
    }
    require(actual == (bound ? BindOutcome::Bound : BindOutcome::Refused) &&
            f.s.valid_checkpoint(old) != bound && (!stored || f.s.valid_checkpoint(newer)) &&
            (!b || (f.s.valid_checkpoint(*b) != bound && *store->guards == unsigned(bound))),
            "quota-denied name was released without replacement or survived real replacement");
}

// Compare a complete settlement quote with independently executed native bindings.
// Different classes occupy whole blocks; an old Host page also owns a State slot.
void native_settlement_geometries(const char* root, std::shared_ptr<const q4::ModelDefinition> model,
    const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor) {
    unsigned waited = 0, refused = 0, moves = 0;
    for (unsigned host_pages : {1U, 2U, 3U})
        for (unsigned device_blocks : {8U, 9U})
            for (unsigned bind_pages : {4U, 5U, 6U}) {
                bool possible = false, deferred = false;
                for (bool stored : {false, true}) {
                    Fixture f(root, model, spec, executor, 32, (host_pages + 1) * page_bytes,
                              false, device_blocks * page_bytes);
                    runtime::ResourceManager<q4::RuntimeTypes> cache(true,
                        {.prefill = {.token_ns_q32 = runtime::kContextCostQ32One}});
                    auto lineage = std::make_shared<runtime::CheckpointGate>("lineage");
                    unsigned order = 0;
                    auto point = [&](unsigned n, TokenId token, auto gate, const char* tag, bool acknowledge, bool reused) {
                        auto seq = f.bind(n, token, 0);
                        f.grant(seq, n);
                        auto h = f.finish(seq);
                        auto base = f.prompt(n, token);
                        auto owner = cache.adopt(f.s, cache.candidates(f.s, base).back(), base, ++order, false);
                        if (reused) {
                            cache.observe_committed(base, 2 * order, 0, n, {&n, 1}, owner);
                            cache.observe_committed(base, 2 * order + 1, 0, n, {&n, 1}, owner);
                        }
                        cache.publish(f.s, owner, h);
                        cache.finish(f.s, owner, base, order);
                        cache.finished_candidate(owner, gate, tag);
                        if (acknowledge) cache.resolve_candidate(gate->digest, tag, true);
                        return h;
                    };
                    auto old = point(64 * host_pages - 1, 21, lineage, "old", true, false);
                    q4::ContextDemand full;
                    full.add_history(0, device_blocks, Memory::Device, {}, 0);
                    while (f.s.checkpoint_state_on_device(old) ||
                           !f.s.plan_reclaim({&old, 1}, {}, full).demotions.empty()) {
                        auto plans = f.s.plan_reclaim({&old, 1}, {}, full);
                        require(!plans.demotions.empty() &&
                                f.s.start_demote(plans.demotions.front()) == runtime::ContextStart::Started,
                                "could not populate old Host endpoint");
                        while (f.s.has_context_operation()) (void)f.s.poll();
                    }
                    point(3, 22, lineage, "new", false, false);
                    for (unsigned i = 0; i != 2; ++i)
                        point(126, 30 + i, std::make_shared<runtime::CheckpointGate>(std::to_string(i)),
                              "keep", true, true);
                    const auto n = 64 * bind_pages - 1;
                    auto base = f.prompt(n, 40);
                    auto cursor = cache.begin_reclaim(f.s, {}, {runtime::ReclaimPurpose::FreshAdmission, 100});
                    unsigned before_settlement = 0;
                    const auto result = bind_after_reclaim(f, cache, cursor, base, {}, before_settlement);
                    if (result == BindOutcome::Bound) break; // No settlement needed.
                    if (stored) require(deferred == (result == BindOutcome::Deferred), "nondeterministic quote");
                    deferred = result == BindOutcome::Deferred;
                    cache.resolve_candidate(lineage->digest, "new", stored);
                    possible |= bind_after_reclaim(f, cache, cursor, base, {}, moves) == BindOutcome::Bound;
                    if (stored) {
                        require(deferred == possible, "native quote and real settlement/bind disagree");
                        deferred ? ++waited : ++refused;
                    }
                }
            }
    require(waited && refused && moves, "native geometries missed a refusal, wait or real transfer");

    for (unsigned frontier : {3U, 63U, 67U})
        for (unsigned peak : {frontier + 1, ((frontier + 63) / 64) * 64 + 1})
            for (bool reuse : {false, true})
                shared_tail_geometry(root, model, spec, executor, frontier, peak, reuse);

    for (bool same_gate : {false, true})
        for (bool stored : {false, true}) {
            for (unsigned frontier : {3U, 63U, 67U})
                for (unsigned waiter : {0U, 99U, 101U})
                    takeover_geometry(root, model, spec, executor, frontier, same_gate, stored, waiter);
            for (unsigned old_pages : {3U, 5U})
                pressure_geometry(root, model, spec, executor, old_pages, same_gate, stored);
            for (auto peer : {Peer::Exact, Peer::Pending, Peer::Denied})
                pressure_geometry(root, model, spec, executor, 3, same_gate, stored, peer);
            if (!same_gate)
                for (unsigned pages : {2U, 3U})
                    pressure_geometry(root, model, spec, executor, pages, false, stored, Peer::Unnamed);
        }

    // Fork a full native page. Reporting the deeper point's release *after* a
    // Host eviction must include that page even though neither holder owned it alone.
    Fixture f(root, model, spec, executor);
    auto shallow_seq = f.bind(64, 71, 0);
    f.grant(shallow_seq, 64);
    auto shallow = f.finish(shallow_seq);
    auto deep_seq = f.bind(65, 71, 0, shallow);
    f.grant(deep_seq, 1);
    auto deep = f.finish(deep_seq);
    auto independent = f.seed(73);
    auto state_move = [&](q4::CheckpointHandle h) {
        q4::ContextDemand state;
        state.add_state({.count = 1});
        return f.s.plan_reclaim({&h, 1}, {}, state).demotions.at(0);
    };
    require(f.s.start_demote(state_move(shallow)) == runtime::ContextStart::Started, "could not seed Host victim");
    while (f.s.has_context_operation()) (void)f.s.poll();
    const auto release = [&](auto& view, q4::CheckpointHandle h) {
        auto plan = view.plan_releases({&h, 1}, {}, {});
        auto selected = plan.inventory->select();
        auto probe = selected.probe({&h, 1});
        return selected.released();
    };
    auto view = f.s.project_reclaim();
    auto first = release(f.s, shallow);
    auto before = release(f.s, deep);
    auto move = state_move(independent);
    view.project_demotion(move, {&shallow, 1}, first);
    auto after = release(view, deep);
    require(after.pages.size() == before.pages.size() + 1 && release(f.s, deep) == before &&
            f.s.start_demote(move, {&shallow, 1}) == runtime::ContextStart::Started,
            "projected Host eviction missed a shared Device page or changed the live inventory");
    while (f.s.has_context_operation()) (void)f.s.poll();
    require(release(f.s, deep) == after, "shared release differed after real Host eviction");
}

// Raw-token input and output only; admission, scheduling, recovery and the codec all
// run on the production EngineCore and Qwen4 Session. No device arithmetic is needed.
struct RawFrontend {
    std::shared_ptr<const text::Tokenizer> tokenizer;
    auto tokenize_text(std::string_view text) const { return tokenizer->encode(text); }
    auto prepare_tokens(std::vector<TokenId> ids, bool reusable) const { return prepared(std::move(ids), reusable); }
    auto make_output_session(const auto&, const StopPolicy& stop, const OutputOptions& output,
                             const auto&, const auto&, const auto&) const {
        return models::frontend::OutputSession({.tokenizer = tokenizer, .stop = stop, .presentation = output}, {}, {});
    }
};
struct ObservedSession : q4::Session {
    using Session::Session;
    mutable std::binary_semaphore* awaiting = nullptr; // accessed on the worker only
    mutable std::binary_semaphore* offered_release = nullptr;
    auto plan_reclaim(std::span<const q4::CheckpointHandle> allowed,
                      std::span<const q4::CheckpointHandle> excluded, const ContextDemand& demand) const {
        auto plan = Session::plan_reclaim(allowed, excluded, demand);
        if (offered_release && !plan.releases.empty())
            std::exchange(offered_release, nullptr)->release();
        if (awaiting && plan.releases.empty() && plan.demotions.empty())
            std::exchange(awaiting, nullptr)->release();
        return plan;
    }
};
struct ObservedModel : q4::RuntimeTypes { using Session = ObservedSession; };

struct AdmissionInstance {
    using ModelContract = q4::RuntimeTypes;
    RawFrontend frontend;
    runtime::Executor<q4::ExecutionTypes>* executor;
    q4::Session* session;
};

enum class CopyPoll { Automatic, Explicit, Prefill, SharedRelease, FoldedRelease, Cancelled };

void export_copy_progress(CopyPoll poll, Fixture& f, std::shared_ptr<const q4::ModelDefinition> model,
                          const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor) {
    using Access = runtime::AdmissionTestAccess;
    const auto point = f.seed(19);
    AdmissionInstance instance{{model->resources().text.tokenizer}, &executor, &f.s};
    EngineOptions options;
    options.max_context = spec.shape.max_context;
    options.max_concurrency = spec.shape.max_concurrency;
    options.context_cache.enabled = true;
    runtime::EngineCore<AdmissionInstance> core(instance, options, {});
    std::optional<decltype(core)::Submission> row;
    require(core.checkpoint_call(decltype(core)::CheckpointCall::Prepare, [&] {
        const bool generating = poll == CopyPoll::Prefill || poll == CopyPoll::SharedRelease;
        if (generating) {
            auto input = prepared({42, 42, 42}, false);
            auto summary = input.summary();
            runtime::ResolvedRequestOptions request;
            request.execution.requested_output_tokens = 1;
            request.execution.allow_prefix_reuse = false;
            request.output.raw = true;
            row.emplace(core.submit(std::move(input), summary, 0, request, OutputConsumerMode::Aggregate, {}));
            require(Access::scan(core), "companion request did not start binding");
            Access::retire_context(core);
        }
        std::optional<q4::SequenceHandle> peer;
        if (poll == CopyPoll::SharedRelease || poll == CopyPoll::FoldedRelease)
            peer = f.bind(3, 31, 1);
        const auto release_peer = [&] {
            require(f.s.abort(*peer).status == runtime::ConsumeStatus::Consumed,
                    "peer residency did not queue its release");
        };
        const auto raw = core.durable_progress_.load(), visible = core.coordinator_progress_.load();
        if (poll == CopyPoll::FoldedRelease) release_peer();
        require(f.s.start_checkpoint_export_host_copy({&point, 1}, poll != CopyPoll::Explicit) ==
                runtime::ContextStart::Started, "missing native Host copy");
        if (poll == CopyPoll::SharedRelease) release_peer();
        if (poll == CopyPoll::Cancelled) f.s.cancel_context();
        if (generating) require(Access::start_prefill(core), "companion prefill did not submit beside the copy");
        require(Access::poll_once_to_idle(core) && core.durable_progress_.load() == raw + 1,
                "copy and companion work did not retire on one raw poll edge");
        require(f.s.checkpoint_export_host_requirements({&point, 1}).empty() == (poll != CopyPoll::Cancelled),
                "Host replica publication did not match copy disposition");
        const auto delta = core.coordinator_progress_.load() - visible;
        switch (poll) {
        case CopyPoll::Automatic: require(delta == 0, "isolated coordinator copy advanced the epoch"); break;
        case CopyPoll::Explicit: require(delta == 1, "explicit copy retirement was hidden"); break;
        case CopyPoll::Prefill: require(delta == 0, "generation made the coordinator's own copy look like relief"); break;
        case CopyPoll::SharedRelease: require(delta == 1, "busy copy hid a separate residency release"); break;
        case CopyPoll::FoldedRelease: require(delta == 1, "copy hid the release carried by its own context frame"); break;
        case CopyPoll::Cancelled: require(delta == 1, "cancelled copy was counted as a published coordinator copy"); break;
        }
    }), "native Host copy did not reach the worker");
    if (row) require(row->wait(nullptr, {}).generated_token_ids == std::vector<TokenId>{11},
                     "companion generation lost its token");
}

enum class Alternative { Unnamed, PinnedQuota, Callback, Exact };
enum class Progress { None, Store, Retire, Proof, ReplaceOracle };

void resident_pause_before_permission(bool named, const char* root, std::shared_ptr<const q4::ModelDefinition> model,
    const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor) {
    using Access = runtime::AdmissionTestAccess;
    Fixture f(root, model, spec, executor, 16, 0, false, (named ? 5 : 3) * page_bytes);
    AdmissionInstance instance{{model->resources().text.tokenizer}, &executor, &f.s};
    struct Handler : runtime::PressureCheckpointHandler {
        std::atomic<unsigned> denied{0}, pending{0};
        bool allows_pressure_loss() const noexcept override { return false; }
        void save_before_eviction(std::span<runtime::PressureCheckpointVictim> victims) noexcept override {
            for (auto& v : victims) {
                if (v.checkpoint_tag == "A") {
                    ++denied;
                    v.outcome = runtime::PressureCheckpointOutcome::Settled;
                    v.reason = DurableReason::Quota;
                } else ++pending;
            }
        }
        runtime::PressureCheckpointOutcome invalidate_saved(std::string_view, std::string_view) noexcept override {
            return runtime::PressureCheckpointOutcome::Settled;
        }
    };
    auto handler = std::make_shared<Handler>();
    std::counting_semaphore<> verdict{0};
    EngineOptions options;
    options.max_context = spec.shape.max_context;
    options.max_concurrency = 2;
    options.context_cache.enabled = true;
    runtime::EngineCore<AdmissionInstance> core(instance, options, {.prefill={.token_ns_q32=runtime::kContextCostQ32One}});
    using Core = decltype(core);
    std::vector<Core::Submission> rows;
    require(core.checkpoint_call(Core::CheckpointCall::Control, [&] {
        auto& cache = Access::catalog(core);
        std::optional<q4::CheckpointHandle> a, b;
        if (named) {
            auto pressure = std::make_unique<runtime::CheckpointPressure>([](auto&, const auto&) { return ProofStatus::Rejected; },
                [&] { core.checkpoint_wake(); verdict.release(); });
            pressure->handler(handler);
            Access::install(core, std::move(pressure));
            a = f.seed(40);
            b = f.seed(41);
            publish_endpoint(f, cache, {*a}, f.prompt(3,40), 1, std::make_shared<runtime::CheckpointGate>("a"), "A", true);
            publish_endpoint(f, cache, {*b}, f.prompt(3,41), 2, std::make_shared<runtime::CheckpointGate>("b"), "B", true);
        }
        for (TokenId token : {42,43}) {
            auto input = prepared(std::vector<TokenId>(64, token), false);
            auto summary = input.summary();
            runtime::ResolvedRequestOptions request;
            request.execution.requested_output_tokens = 2;
            request.execution.allow_prefix_reuse = false;
            request.output.raw = true;
            rows.emplace_back(core.submit(std::move(input),summary,0,request,OutputConsumerMode::Aggregate,{}));
        }
        Access::prefill_residents(core);
        if (named) {
            Access::reserve_decode(core);
            require(verdict.try_acquire_for(std::chrono::seconds(2)) && handler->denied == 1,
                    "resident did not consult terminal victim A");
        }
        Access::reserve_decode(core);
        require(Access::paused_other(core), "resident waited for B instead of pausing the other decode row");
        require(!named || (f.s.valid_checkpoint(*a) && f.s.valid_checkpoint(*b) && !handler->pending),
                "permission-free pause consulted or spent a named endpoint");
    }), "could not drive resident turn");
    for (unsigned i = 0; i < rows.size(); ++i) {
        const auto result = rows[i].wait(nullptr, {});
        require(result.generated_token_ids == std::vector<TokenId>(2,11) &&
                result.stats.scheduling.preemptions == i && result.stats.scheduling.replayed_tokens == 64*i,
                "resident pause/replay changed the committed history");
    }
}

// The engine, placement and verifier are real. Scripted providers control the
// save verdict and either supply the terminal epoch or use notification fallback.
void admission_history(const char* root, std::shared_ptr<const q4::ModelDefinition> model,
                       const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor,
                       unsigned refusals, Alternative alternative, unsigned waiter, Progress event,
                       bool scoped_epoch = false, bool before_scan = false) {
    using namespace std::chrono_literals;
    using Access = runtime::AdmissionTestAccess;
    const unsigned owners = refusals + 1 + bool(waiter) + (event == Progress::Retire);
    Fixture f(root, model, spec, executor, owners, 0, false,
              (owners + (owners + 3) / 4) * page_bytes);
    AdmissionInstance instance{{model->resources().text.tokenizer}, &executor, &f.s};
    struct Handler : runtime::PressureCheckpointHandler {
        std::counting_semaphore<> pending{0};
        std::mutex mutex;
        std::set<std::string> terminals;
        bool repeated = false;
        bool scoped = false;
        std::atomic<std::uint64_t> revision{0};
        std::pair<unsigned, bool> observations() {
            std::lock_guard lock(mutex);
            return {unsigned(terminals.size()), repeated};
        }
        std::optional<std::uint64_t> terminal_revision() const noexcept override {
            return scoped ? std::optional(revision.load()) : std::nullopt;
        }
        bool allows_pressure_loss() const noexcept override { return false; }
        void save_before_eviction(std::span<runtime::PressureCheckpointVictim> victims) noexcept override {
            for (auto& v : victims) {
                if (v.checkpoint_tag == "pinned") {
                    pending.release(); // the disk reader is not released by this history
                } else {
                    std::lock_guard lock(mutex);
                    repeated |= !terminals.emplace(v.session_sha256).second;
                    v.outcome = runtime::PressureCheckpointOutcome::Settled;
                    v.reason = DurableReason::Quota;
                }
            }
        }
        runtime::PressureCheckpointOutcome invalidate_saved(std::string_view, std::string_view) noexcept override {
            return runtime::PressureCheckpointOutcome::Settled;
        }
    };
    auto handler = std::make_shared<Handler>();
    handler->scoped = scoped_epoch;
    auto store = std::make_shared<PeerStore>();
    std::counting_semaphore<> wake{0};
    runtime::CheckpointPressure pressure([&](auto& proof, const auto& bound) {
        auto reader = proof.reader();
        auto set = codec::read_index(*reader, bound);
        f.s.validate_checkpoint_import(set, *reader, bound);
        return ProofStatus::Available;
    }, [&] { wake.release(); });
    pressure.handler(handler);
    pressure.oracle(store);
    EngineOptions options;
    options.max_context = spec.shape.max_context;
    options.max_concurrency = spec.shape.max_concurrency;
    options.context_cache.enabled = true;
    runtime::EngineCore<AdmissionInstance> core(instance, options, {.prefill = {.token_ns_q32 = runtime::kContextCostQ32One}});
    using Core = decltype(core);
    std::optional<Core::Submission> row;
    std::optional<q4::CheckpointHandle> source;
    require(core.checkpoint_call(Core::CheckpointCall::Control, [&] {
        auto& cache = Access::catalog(core);
        Access::next_request(core);
        cache.pressure = &pressure;
        const bool exact = alternative == Alternative::Exact;
        auto first = std::make_shared<runtime::CheckpointGate>(exact ? "first" : "peer");
        std::vector<q4::CheckpointHandle> refused;
        for (unsigned i = 0; i < refusals; ++i) {
            auto point = f.seed(40 + i);
            publish_endpoint(f, cache, {point}, f.prompt(3, 40+i), i+1,
                i ? std::make_shared<runtime::CheckpointGate>(std::to_string(i)) : first, "saved", true);
            refused.push_back(point);
        }
        const auto b = f.seed(140);
        auto gate = alternative == Alternative::Unnamed ? nullptr :
            event == Progress::Store ? first : std::make_shared<runtime::CheckpointGate>(exact ? "peer" : "alternative");
        publish_endpoint(f, cache, {b}, f.prompt(3,140), refusals+1, gate, exact ? "saved" : "pinned",
                         alternative == Alternative::PinnedQuota || exact);
        std::optional<q4::CheckpointHandle> borrowed;
        std::optional<q4::CheckpointExport> pin, source_reader;
        if (event == Progress::Retire) {
            borrowed = f.seed(141);
            publish_endpoint(f, cache, {*borrowed}, f.prompt(3,141), refusals+2, {}, "", false);
            pin.emplace(f.lease(*borrowed));
        }
        const bool proof_event = event == Progress::Proof || event == Progress::ReplaceOracle;
        if (proof_event || exact) {
            std::ranges::fill(f.rank->memory[0], std::byte{});
            (void)f.save(exact ? b : refused.front());
            if (exact) store->root = f.root;
        }
        if (waiter) {
            source = f.seed(142);
            auto base = f.prompt(4,142);
            publish_endpoint(f, cache, {*source}, base, refusals+3, {}, "", false);
            auto choice = cache.candidates(f.s, base, UINT32_MAX, {}, waiter).front();
            require(choice.source.checkpoint == source && cache.prepare_source(f.s, base, choice, waiter),
                    "waiting reference missed its live source");
            cache.retain_source(f.s, waiter, choice);
            // A terminal result must already exist before the Move becomes
            // available. Releasing its native reader is not permission for B.
            if (waiter > 100) source_reader.emplace(f.lease(*source));
        }
        auto input = prepared(std::vector<TokenId>(4, waiter ? 142 : 143));
        auto summary = input.summary();
        runtime::ResolvedRequestOptions request;
        request.execution.requested_output_tokens = 1;
        request.execution.allow_prefix_reuse = true;
        request.output.raw = true;
        row.emplace(core.submit(std::move(input), summary, 0, request, OutputConsumerMode::Aggregate, {}));

        const auto advance = [&] {
            if (event == Progress::Proof) {
                store->root = f.root;
                ++handler->revision;
                pressure.notified();
            } else if (event == Progress::ReplaceOracle) {
                store = std::make_shared<PeerStore>();
                store->root = f.root;
                pressure.oracle(store); // handler revision unchanged
            } else if (event == Progress::Store) {
                cache.resolve_candidate(first->digest, "pinned", true);
            } else {
                pin.reset();
            }
        };
        if (before_scan) advance();
        const auto revision = f.s.checkpoint_catalog_revision();
        const auto residency = f.s.residency_revision();
        const auto bound = [&] { return Access::scan(core); };
        bool placed = bound();
        for (unsigned i = 0; !placed && i < refusals + exact; ++i) {
            require(wake.try_acquire_for(2s), "admission parked on an unrelated pending permission");
            require(f.s.checkpoint_catalog_revision() == revision && f.s.residency_revision() == residency &&
                    !*store->guards, "an ungranted scan changed native ownership");
            // A root has one independently sufficient victim per job. With a
            // retained source the Fork and root may consult overlapping closures
            // in the same pass, before either terminal result can be consumed.
            const auto [unique, repeated] = handler->observations();
            if (!unique || (!waiter && (unique != i+1 || repeated))) {
                throw std::runtime_error("unexpected terminal consultations: unique=" +
                    std::to_string(unique) + " repeated=" + std::to_string(repeated) +
                    " wake=" + std::to_string(i+1) + " refusals=" + std::to_string(refusals) +
                    " alternative=" + std::to_string(int(alternative)) + " waiter=" + std::to_string(waiter) +
                    " progress=" + std::to_string(int(event)) + " scoped=" + std::to_string(scoped_epoch));
            }
            // The service announces completion of terminal saves on the same
            // notification channel as a commit. The proof revision did not change.
            if (scoped_epoch) for (unsigned j = 0; j < 3; ++j) pressure.notified();
            source_reader.reset();
            placed = bound();
            if (!before_scan && event != Progress::None && unique == refusals) break;
        }
        if (event == Progress::None) {
            require(placed, waiter ? "pending alternative hid live revoking bind" :
                                     "terminal scan never reached legal unnamed release");
            require(*store->guards == unsigned(exact) && (!exact || handler->observations() == std::pair{refusals+1,false}),
                    "legal alternative did not follow the complete terminal scan");
        } else if (before_scan) {
            require(placed && *store->guards == unsigned(proof_event),
                    "admission waited for progress already delivered");
        } else {
            require(!placed && handler->observations().first == refusals &&
                    f.s.checkpoint_catalog_revision() == revision && !*store->guards &&
                    std::ranges::all_of(refused, [&](auto h){ return f.s.valid_checkpoint(h); }),
                    "request did not wait for the required progress");
            if (alternative == Alternative::PinnedQuota)
                require(handler->pending.try_acquire_for(2s), "missing pinned-quota permission");
            require(!bound(), "spurious wake released protected capacity");
            advance();
            placed = bound();
            for (unsigned i = 0; !placed && i <= refusals; ++i) {
                require(wake.try_acquire_for(2s), "relevant progress left admission parked");
                placed = bound();
            }
            require(placed && *store->guards == unsigned(proof_event),
                    "progress did not bind with exactly the required live proof");
        }
        require(f.s.valid_checkpoint(b) == (!exact && (alternative != Alternative::Unnamed || waiter > 100)) &&
                (!source || (bool(cache.retained_source(waiter)) == (waiter < 100) &&
                 cache.source_revocations(waiter) == unsigned(waiter > 100))) &&
                (!borrowed || !f.s.valid_checkpoint(*borrowed)), "wrong live release or source revocation");
        for (unsigned i = 0; i < refused.size(); ++i)
            require(f.s.valid_checkpoint(refused[i]) == (i || (!proof_event && event != Progress::Store)),
                    "terminal owner was released without proof or supersession");
    }), "could not drive engine admission");
    require(row->wait(nullptr, {}).generated_token_ids == std::vector<TokenId>{11},
            "admitted native binding did not finish");
    if (source) require(core.checkpoint_call(Core::CheckpointCall::Prepare, [&] {
        require(f.s.valid_checkpoint(*source) == (waiter < 100), "native publication did not honor the actual Move/Fork");
    }), "could not inspect published binding");
}

enum class ServiceEdge { Slot, Status, InvalidateFull, RefusedRestore, Explicit, MixedPending, TransientPending, MixedDenial, WrongTag };

// Capture real native bytes before the Engine worker owns the fixture. The disk
// writer, producer table, proof reader, and live placement still run in the test.
struct AdmissionExport {
    fs::path path;
    DurableCheckpointStats stats;
    Json files;

    AdmissionExport(Fixture& f, q4::CheckpointHandle point, fs::path path) : path(std::move(path)) {
        Writer capture(this->path);
        stats = f.lease(point).write(capture);
        files = std::move(capture.inventory);
    }
    runtime::DurableExportResult deliver(ContinuationCheckpointWriter& writer) const {
        for (const auto& [name, info] : files.items()) {
            const auto payload = disk::read(path / name);
            if (!writer.write_file(name, 0, payload.size(), disk::bytes(payload), info.at(1).get<unsigned>()))
                return {.reason = DurableReason::IoUnavailable};
        }
        return {.state = runtime::DurableExportState::Exported, .reason = DurableReason::None,
                .stats = stats, .captured_epoch = {1}};
    }
};

enum class ScanRecovery { None, Younger, Publication, Frozen, QueuedInitial, QueuedGuard, QueuedMixed };

void exhausted_scan(ScanRecovery recovery, const char* root, std::shared_ptr<const q4::ModelDefinition> model,
                    const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor) {
    using namespace std::chrono_literals;
    using Access = runtime::AdmissionTestAccess;
    constexpr unsigned owners = runtime::kDurableMaxPoints + 1;
    const bool frozen = recovery == ScanRecovery::Frozen;
    const bool queued_initial = recovery == ScanRecovery::QueuedInitial;
    const bool queued_guard = recovery == ScanRecovery::QueuedGuard;
    const bool queued = queued_initial || queued_guard;
    const bool mixed = recovery == ScanRecovery::QueuedMixed;
    const bool pin_blocked = frozen || queued;
    const unsigned scan_reads = 2 * owners * (1 + mixed);
    const unsigned reads_before_cancel = scan_reads + !queued_initial;
    const unsigned points_needed = owners * (1 + mixed) + pin_blocked;
    Fixture f(root, model, spec, executor, points_needed, 0, false,
              (points_needed + (points_needed + 3) / 4) * page_bytes);
    disk::SaturatedReads readers(f.root / "queue");
    struct Oracle final : ReclaimableSessionOracle {
        sv::SessionCheckpointStore store;
        mutable std::binary_semaphore passed{0};
        explicit Oracle(sv::SessionCheckpointStore store) : store(std::move(store)) {}
        ProofLookup pin_recoverable(std::string_view key, std::string_view tag) const noexcept override {
            if (tag == "resp-probe") passed.release();
            return store.pin_recoverable(key, tag);
        }
    };
    auto identity = disk::identity().runtime();
    identity.native_layout = *f.options.checkpoint_layout;
    const sv::CheckpointIdentity fingerprint(std::move(identity));
    auto storage = disk::store_options(f.root / "store");
    auto oracle = std::make_shared<Oracle>(sv::SessionCheckpointStore(storage, fingerprint, readers.queue));
    std::counting_semaphore<> verdict{0};
    std::binary_semaphore reading{0}, finish_read{0};
    std::promise<void> dispatch, initial;
    const auto resume_dispatch = dispatch.get_future();
    const auto resume_initial = initial.get_future();
    std::atomic<unsigned> reads{0};
    AdmissionInstance instance{{model->resources().text.tokenizer}, &executor, &f.s};
    EngineOptions options;
    options.max_context = spec.shape.max_context;
    options.max_concurrency = spec.shape.max_concurrency;
    options.context_cache.enabled = true;
    runtime::EngineCore<AdmissionInstance> core(instance, options, {.prefill = {.token_ns_q32 = runtime::kContextCostQ32One}});
    using Core = decltype(core);
    auto pressure = std::make_unique<runtime::CheckpointPressure>([&](auto& proof, const auto& bound) {
        // The last owner's retry fails first. The younger row's new read for
        // the first owner succeeds, with no publication or native catalog change.
        if (++reads == 2 * owners + 1 && (recovery == ScanRecovery::Younger || frozen || queued_guard)) {
            if (frozen) {
                reading.release();
                if (!finish_read.try_acquire_for(3s)) throw std::runtime_error("younger read was not released");
            }
            readers.drain();
        }
        auto reader = proof.reader();
        f.s.validate_checkpoint_import(codec::read_index(*reader, bound), *reader, bound);
        return ProofStatus::Available;
    }, [&] {
        core.checkpoint_wake();
        verdict.release();
        // Park between jobs, after publishing the last unreadable verdict
        // (initial) or A's fresh Ready proof (guard), not inside the next read.
        if (mixed && reads == scan_reads) resume_initial.wait();
        if ((queued || mixed) && reads == reads_before_cancel) resume_dispatch.wait();
    });
    pressure->oracle(oracle); // no producer for any of the alternatives
    if (recovery == ScanRecovery::Publication) {
        struct Settled : runtime::PressureCheckpointHandler {
            const sv::CheckpointTerminalSignal& terminal;
            explicit Settled(const sv::CheckpointTerminalSignal& terminal) : terminal(terminal) {}
            std::optional<std::uint64_t> terminal_revision() const noexcept override { return terminal.revision(); }
            bool allows_pressure_loss() const noexcept override { return false; }
            void save_before_eviction(std::span<runtime::PressureCheckpointVictim> victims) noexcept override {
                for (auto& victim : victims) victim.outcome = runtime::PressureCheckpointOutcome::Settled;
            }
            runtime::PressureCheckpointOutcome invalidate_saved(std::string_view, std::string_view) noexcept override {
                return runtime::PressureCheckpointOutcome::Settled;
            }
        };
        pressure->handler(std::make_shared<Settled>(oracle->store.terminal()));
    }
    std::optional<Core::Submission> row, younger;
    require(core.checkpoint_call(Core::CheckpointCall::Control, [&] {
        auto resume = std::move(dispatch); // also unblocks the verifier on fixture failure
        auto start = std::move(initial);
        auto& cache = Access::catalog(core);
        Access::install(core, std::move(pressure));
        Access::next_request(core);
        std::vector<q4::CheckpointHandle> points;
        std::optional<AdmissionExport> first_capture, peer_capture;
        std::optional<q4::CheckpointExport> peer_lease;
        std::string first_key;
        const auto key_for = [](unsigned i) {
            const auto id = std::to_string(i);
            return std::string(64-id.size(), 'a') + id;
        };
        const auto footprint = [&] { return io::DurableDirectory::open_root(storage.root, false).tree_bytes(); };
        std::ranges::fill(f.rank->memory[0], std::byte{});
        for (unsigned i = 0; i < points_needed; ++i) {
            const auto id = std::to_string(i);
            const auto key = key_for(i);
            const auto h = f.seed(40+i);
            points.push_back(h);
            publish_endpoint(f, cache, {h}, f.prompt(3,40+i), i+1, std::make_shared<runtime::CheckpointGate>(key), "resp-a", true);
            AdmissionExport capture(f, h, f.root / ("export-" + id));
            if (pin_blocked && i == 1) {
                peer_capture.emplace(std::move(capture));
                // Keep B out of the initial exhaustion scan. When its native
                // reader leaves it ranks just after A, ahead of other reads.
                peer_lease.emplace(f.lease(h));
                continue;
            }
            require(oracle->store.save(disk::snapshot(key), [&](auto& w) { return capture.deliver(w); },
                                       disk::publish).committed(), "could not seed exact generation");
            if (i == 0 && (recovery == ScanRecovery::Publication || pin_blocked)) {
                first_key = key;
                first_capture.emplace(std::move(capture));
                if (pin_blocked) storage.quota_bytes = footprint() + 128;
            }
        }
        std::vector<sv::VerifiedSessionCheckpoint> pins;
        std::shared_ptr<sv::AutomaticCheckpointQueue> producer;
        struct Drain {
            std::shared_ptr<sv::AutomaticCheckpointQueue>& queue;
            ~Drain() { if (queue) queue->drain(); }
        };
        std::binary_semaphore blocked{0}, saved{0};
        std::binary_semaphore writer_done{0};
        std::atomic<unsigned> attempts{0};
        const auto peer = key_for(1);
        std::binary_semaphore slot_available{0};
        std::atomic<bool> slot_notified{false};
        std::future<void> release_save, release_slot;
        Drain drain{producer};
        std::promise<void> refuse_slot, deliver_slot;
        if (pin_blocked) {
            // A same-size replacement fits beside pinned A. B's larger snapshot
            // needs one unpinned current; only A's outside reader will leave.
            storage.quota_bytes += footprint();
            cache.pressure->oracle({});
            oracle.reset();
            oracle = std::make_shared<Oracle>(sv::SessionCheckpointStore(storage, fingerprint, readers.queue));
            cache.pressure->oracle(oracle);
            for (unsigned i = 0; i < points_needed; ++i)
                if (i != 1) pins.push_back(oracle->store.load(key_for(i)).checkpoint.value());
            producer = std::make_shared<sv::AutomaticCheckpointQueue>(oracle->store.terminal(),
                [&](std::string_view digest, auto) -> sv::AutomaticCheckpointResult {
                    if (digest.starts_with('d')) return {.reason = DurableReason::TagMismatch, .awaiting_publication = true};
                    if (digest != peer) return {.reason = DurableReason::NoSessionRecords};
                    if (++attempts == 2 && !writer_done.try_acquire_for(3s)) return {.reason = DurableReason::Cancelled};
                    auto snapshot = disk::snapshot(peer);
                    snapshot.records.front().response["instructions"] = std::string(1024, 'x');
                    const auto result = oracle->store.save(snapshot, [&](auto& w) { return peer_capture->deliver(w); },
                                                           disk::publish);
                    if (result.pinned_quota) blocked.release();
                    if (result.committed()) saved.release();
                    return {.reason = result.reason, .pinned_quota = result.pinned_quota};
                }, [&] { return sv::CheckpointSaveProgress{.storage = oracle->store.terminal().storage()}; },
                [&](auto) { cache.pressure->notified(); core.checkpoint_wake(); verdict.release(); },
                [](const auto&) { return false; });
            cache.pressure->handler(producer);
            // B occupies one real pin-blocked slot. The other 65 owners get
            // a terminal no-slot answer and must prove their own exact bytes.
            for (unsigned i = 0; i < 64; ++i) {
                const auto key = i ? "d" + std::to_string(i) : peer;
                runtime::PressureCheckpointVictim v{key, "resp-a"};
                producer->save_before_eviction({&v, 1});
            }
            require(blocked.try_acquire_for(3s), "later owner did not reach pinned quota");
        }
        if (mixed) {
            // Each cut needs two owners. Both initially have exact bytes but no
            // producer slot. Hold the oldest unrelated save until R1 is spent.
            release_save = refuse_slot.get_future();
            release_slot = deliver_slot.get_future();
            producer = std::make_shared<sv::AutomaticCheckpointQueue>(oracle->store.terminal(),
                [&](std::string_view key, auto) -> sv::AutomaticCheckpointResult {
                    if (key == "d0") {
                        release_save.wait();
                        return {.reason = DurableReason::NoSessionRecords};
                    }
                    if (key.starts_with('d')) return {.reason = DurableReason::TagMismatch, .awaiting_publication = true};
                    // As in a disk-only automatic save, settle on exact existing coverage.
                    return {.reason = oracle->store.load_exact(key, "resp-a").checkpoint
                                      ? DurableReason::None : DurableReason::NoSessionRecords};
                }, [] { return sv::CheckpointSaveProgress{}; }, [&](auto event) {
                    if (event == sv::CheckpointQueueWake::SlotAvailable && !slot_notified.exchange(true)) {
                        slot_available.release(); // the queue lock is already released
                        release_slot.wait();
                    }
                    cache.pressure->notified();
                    core.checkpoint_wake();
                    verdict.release();
                }, [](const auto&) { return false; });
            cache.pressure->handler(producer);
            for (unsigned i = 0; i < 64; ++i) {
                const auto key = "d" + std::to_string(i);
                runtime::PressureCheckpointVictim v{key, "resp-a"};
                producer->save_before_eviction({&v, 1});
            }
        }
        const auto submit = [&](TokenId token) {
            auto input = prepared(std::vector<TokenId>(mixed ? 127 : 4, token), false);
            const auto summary = input.summary();
            runtime::ResolvedRequestOptions request;
            request.execution.requested_output_tokens = 1;
            request.execution.allow_prefix_reuse = false;
            request.output.raw = true;
            return core.submit(std::move(input), summary, 0, request, OutputConsumerMode::Aggregate, {});
        };
        row.emplace(submit(143));
        // Every cut is independently sufficient and still named. Hold the
        // reader queue full: no proof, catalog or provider revision moves.
        readers.fill();
        const auto revision = f.s.checkpoint_catalog_revision();
        for (unsigned i = 0; i < 2 * owners; ++i) {
            if (i == 2 * owners - 1 && (recovery == ScanRecovery::Younger || pin_blocked || mixed)) younger.emplace(submit(144));
            require(!Access::scan(core) && verdict.try_acquire_for(2s), "missing queue-full verifier completion");
        }
        if (mixed) {
            require(reads == scan_reads, "older admission did not exhaust the two-owner cuts");
            refuse_slot.set_value();
            require(slot_available.try_acquire_for(3s), "unrelated refusal did not expose a producer slot");
            start.set_value();
            // R2's fresh verification takes the slot for the first owner; the
            // second still hits the saturated reader. Park *after* this verdict.
            require(verdict.try_acquire_for(3s) && reads == reads_before_cancel, "missing mixed producer/read verdict");
            require(!Access::scan(core), "mixed verdict licensed native release");
            younger.reset();
            Access::expire_pending(core);
            resume.set_value();
            require(verdict.try_acquire_for(3s), "no wake after cancelling the mixed retry");
            {
                using Pressure = runtime::CheckpointPressure;
                Pressure::Selection r1(cache.pressure, 100, Pressure::Purpose::Admission);
                require(cache.permit(std::span(points).first(2), true).access == runtime::CheckpointAccess::Pending,
                        "discarding the queued mixed retry lost the older admission's live producer");
            }
            cache.waiting_for_checkpoint = false;
            require(!Access::scan(core) && cache.waiting_for_checkpoint && reads == reads_before_cancel &&
                    f.s.checkpoint_catalog_revision() == revision,
                    "older admission did not defer without reading or releasing a mixed victim");
            readers.drain();
            deliver_slot.set_value();
            bool bound = false;
            const auto until = std::chrono::steady_clock::now() + 3s;
            while (!bound && verdict.try_acquire_until(until)) bound = Access::scan(core);
            require(bound && !f.s.valid_checkpoint(points[0]) && !f.s.valid_checkpoint(points[1]) &&
                    std::ranges::all_of(points | std::views::drop(2), [&](auto h) { return f.s.valid_checkpoint(h); }),
                    "slot and producer progress did not bind the older admission on its proven pair");
            return;
        }
        if (pin_blocked) {
            if (frozen) {
                require(reading.try_acquire_for(3s), "younger admission did not start its new read");
                require(!Access::scan(core), "running proof released an owner");
                younger.reset();
                Access::expire_pending(core);
                peer_lease.reset();
                pins.front() = {}; // the running proof now owns the observed pin
                finish_read.release();
                require(verdict.try_acquire_for(3s) && reads == 2 * owners + 1, "cancelled read lost the older waiter");
            } else {
                if (queued_guard)
                    require(verdict.try_acquire_for(3s) && reads == reads_before_cancel, "missing younger Ready proof");
                else
                    readers.drain(); // a newly dispatched A would obtain a usable pin
                peer_lease.reset();
            }
            if (queued_initial) {
                require(!Access::scan(core), "queued initial proof released an owner");
            } else {
                static std::binary_semaphore at_pointer{0}, refuse{0};
                auto writer = std::async(std::launch::async, [&] {
                    disk::hook.store(+[](disk::Fault op, std::string_view name) {
                        if (op != disk::Fault::BeforeRename || name != "current") return 0;
                        at_pointer.release();
                        (void)refuse.try_acquire_for(3s);
                        return ENOSPC;
                    });
                    const auto result = oracle->store.save(disk::snapshot(first_key),
                        [&](auto& w) { return first_capture->deliver(w); }, disk::publish);
                    disk::hook.store(nullptr);
                    return result;
                });
                const bool held = at_pointer.try_acquire_for(3s);
                const bool parked = held && !Access::scan(core) && cache.waiting_for_checkpoint;
                // R1 detached on the frozen guard; R2 queued its permitted retry.
                // R1 rejoins on the next pass while the verifier is still fenced.
                const bool rejoined = !queued_guard || (parked && !Access::scan(core));
                refuse.release();
                const auto result = writer.get();
                require(parked && rejoined && result.reason == DurableReason::Capacity &&
                        f.s.checkpoint_catalog_revision() == revision,
                        "frozen or failed replacement licensed native release");
            }
            if (queued) {
                younger.reset();
                Access::expire_pending(core);
                // Fence the other side of dispatch with a different exact tag on
                // C. This consultation follows A in the verifier queue and cannot
                // pin A, free a producer slot, or advance its read epoch.
                using Pressure = runtime::CheckpointPressure;
                Pressure::Selection probe(cache.pressure, 1, Pressure::Purpose::Execution);
                require(cache.pressure->permit({{key_for(2), "resp-probe"}}).access == runtime::CheckpointAccess::Pending,
                        "could not queue the verifier fence");
                resume.set_value();
                require(oracle->passed.try_acquire_for(3s), "verifier did not pass cancelled work");
                pins.front() = {}; // the last outside status reader leaves
            }
            writer_done.release();
            if (!saved.try_acquire_for(3s)) {
                if (queued && reads != reads_before_cancel)
                    throw std::runtime_error(queued_initial
                        ? "queued initial verification re-pinned A after the last unspent waiter cancelled"
                        : "queued guard retry re-pinned A after the last unspent waiter cancelled");
                require(!verdict.try_acquire(), "another verifier wake remained after the frozen scan");
                throw std::runtime_error("spent waiter kept the pin blocking the later owner's save");
            }
            require(reads == reads_before_cancel,
                    "spent waiter started another verification before producer progress");
            bool bound = false;
            const auto until = std::chrono::steady_clock::now() + 3s;
            while (!bound && verdict.try_acquire_until(until)) bound = Access::scan(core);
            require(bound && !f.s.valid_checkpoint(points[1]) &&
                    std::ranges::count_if(points, [&](auto p) { return !f.s.valid_checkpoint(p); }) == 1,
                    "later owner's saved generation did not rearm admission");
            return;
        } else if (recovery == ScanRecovery::Younger) {
            require(verdict.try_acquire_for(2s) && reads == 2 * owners + 1 &&
                    f.s.checkpoint_catalog_revision() == revision, "younger admission did not complete its new read");
            require(Access::scan(core), "older admission ignored the younger row's ready proof");
        } else if (recovery == ScanRecovery::Publication) {
            readers.drain();
            // The store has published the replacement, but its notification has
            // not reached pressure. Run the entire next scan inside that window.
            auto& signal = oracle->store.terminal();
            const auto epoch = signal.revision();
            std::binary_semaphore entered{0}, resume{0};
            sv::CheckpointTerminalSignal::Wake listen = [&] {
                entered.release();
                resume.acquire();
                cache.pressure->notified();
            };
            signal.listen(listen);
            auto writer = std::async(std::launch::async, [&] {
                return oracle->store.save(disk::snapshot(first_key),
                    [&](auto& w) { return first_capture->deliver(w); }, disk::publish);
            });
            const bool published = entered.try_acquire_for(2s) && signal.revision() != epoch;
            const bool rechecked = published && !Access::scan(core) && verdict.try_acquire_for(2s);
            const bool bound = rechecked && Access::scan(core);
            resume.release();
            const auto saved = writer.get();
            signal.disconnect();
            require(saved.committed() && published, "replacement did not enter its publication listener");
            require(bound, "old read budget refused admission before the publication listener returned");
        }
        if (recovery != ScanRecovery::None) {
            require(!f.s.valid_checkpoint(points.front()) &&
                    std::ranges::all_of(points | std::views::drop(1), [&](auto h) { return f.s.valid_checkpoint(h); }),
                    "recovered admission did not release exactly its first proven owner");
            return;
        }
        cache.waiting_for_checkpoint = false;
        require(!Access::scan(core) && !cache.waiting_for_checkpoint && reads == 2 * owners &&
                f.s.checkpoint_catalog_revision() == revision &&
                std::ranges::all_of(points, [&](auto h) { return f.s.valid_checkpoint(h); }),
                "exhausted admission restarted a read after verifier eviction");
    }), "could not drive exhausted admission");
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    if (recovery != ScanRecovery::None) {
        require(row->wait(nullptr, CancellationView([&] { return std::chrono::steady_clock::now() >= deadline; }))
                    .generated_token_ids == std::vector<TokenId>{11}, "older admission did not finish");
        return;
    }
    try { (void)row->wait(nullptr, CancellationView([&] { return std::chrono::steady_clock::now() >= deadline; })); }
    catch (const RequestError& error) { if (error.kind() == RequestErrorKind::Overloaded) return; throw; }
    throw std::runtime_error("unreadable alternatives did not refuse the submission");
}

void service_admission(ServiceEdge event, const char* root, std::shared_ptr<const q4::ModelDefinition> model,
                       const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor) {
    using namespace std::chrono_literals;
    using Access = runtime::AdmissionTestAccess;
    using Reason = DurableReason;
    using Publication = sv::CheckpointResponsePublication;
    const bool wrong_tag = event == ServiceEdge::WrongTag;
    const bool three = event == ServiceEdge::MixedDenial || wrong_tag;
    const bool transient = event == ServiceEdge::TransientPending || three;
    const bool recovers = transient && !three;
    const bool pending_peer = event == ServiceEdge::MixedPending || transient;
    const bool explicit_save = event == ServiceEdge::Explicit;
    const bool mixed = event == ServiceEdge::InvalidateFull || pending_peer;
    const bool uncertain = event == ServiceEdge::Status || event == ServiceEdge::RefusedRestore;
    constexpr char tag[] = "resp-a";
    const std::string held_digest(64, 'c');
    const std::string denied_digest(64, '9');
    Fixture f(root, model, spec, executor, three ? 3 : 2, 0, false, (three ? 7 : mixed ? 6 : 3) * page_bytes);
    // The installed service can outlive its local facade through the Engine.
    std::optional<disk::SaturatedReads> readers;
    if (transient) readers.emplace(f.root / "queue");
    std::shared_ptr<runtime::ContinuationCheckpointReadQueue> queue =
        transient ? readers->queue : std::make_shared<disk::FileReadQueue>();
    const auto seed = [&](unsigned n, TokenId token) {
        const auto seq = f.bind(n, token, 0);
        f.grant(seq, n);
        return f.finish(seq);
    };
    const unsigned na = mixed ? 191 : 3, nb = mixed ? 127 : 3;
    const auto a = seed(na, 40), b = seed(nb, 41);
    std::optional<q4::CheckpointHandle> c;
    if (three) c = seed(63, 43);
    std::ranges::fill(f.rank->memory[0], std::byte{});
    const AdmissionExport export_a(f, a, f.root / "export-a");
    std::optional<AdmissionExport> export_b;
    if (mixed) export_b.emplace(f, b, f.root / "export-b");

    auto response_a = disk::snapshot();
    auto response_b = disk::snapshot(disk::foreign);
    response_b.records.back().publication_order = 2;
    const auto response = [&](std::string_view digest) -> const sv::OpenAIResponseStoreSnapshot* {
        if (digest == disk::session) return &response_a;
        if (digest == disk::foreign) return &response_b;
        return nullptr;
    };
    std::counting_semaphore<> activity{0};
    std::binary_semaphore entered{0}, resume{0};
    std::counting_semaphore<> pin_blocked{0};
    std::optional<sv::VerifiedSessionCheckpoint> reader;
    std::atomic<unsigned> verdicts{0}, notices{0}, reads{0}, checked{0}, losses{0};
    const auto await = [&](auto ready, const char* message) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!ready()) require(activity.try_acquire_until(deadline), message);
    };
    struct ClearFault { ~ClearFault() { disk::hook.store(nullptr); } } clear_fault;
    std::mutex notify_mutex;
    // Interpose only on the explicit caller, after its real storage notification.
    static thread_local std::function<void()> on_storage;
    runtime::CheckpointPressure* coordinator = nullptr;
    AdmissionInstance instance{{model->resources().text.tokenizer}, &executor, &f.s};
    EngineOptions options;
    options.max_context = spec.shape.max_context;
    options.max_concurrency = spec.shape.max_concurrency;
    options.context_cache.enabled = true;
    runtime::EngineCore<AdmissionInstance> core(instance, options, {.prefill = {.token_ns_q32 = runtime::kContextCostQ32One}});
    using Core = decltype(core);
    auto pressure = std::make_unique<runtime::CheckpointPressure>([&](auto& proof, const auto& bound) {
        ++reads;
        auto reader = proof.reader();
        require(proof.fingerprint().native_layout == *f.options.checkpoint_layout, "wrong native proof layout");
        f.s.validate_checkpoint_import(codec::read_index(*reader, bound), *reader, bound);
        ++checked;
        return ProofStatus::Available;
    }, [&] { core.checkpoint_wake(); ++verdicts; activity.release(); });
    coordinator = pressure.get();
    auto fingerprint = disk::identity().runtime();
    fingerprint.native_layout = *f.options.checkpoint_layout;
    const sv::CheckpointIdentity identity(std::move(fingerprint));
    auto storage = disk::store_options(f.root / "store");
    const std::string pin_key(64, 'e');
    const auto write_pin_target = [&](const sv::SessionCheckpointStore& store) {
        auto snapshot = disk::snapshot(pin_key);
        snapshot.records.front().response["instructions"] = std::string(4096, 'x');
        return store.save(snapshot, [&](auto& writer) { return export_a.deliver(writer); }, disk::publish).committed();
    };
    if (pending_peer) {
        // Leave no space for B while the seed generations are pinned.
        // In the transient case, unpinning just the unrelated one suffices.
        sv::SessionCheckpointStore sizing(storage, identity, queue);
        require(write_pin_target(sizing), "could not size quota");
        if (wrong_tag) {
            const AdmissionExport old(f, *c, f.root / "export-c");
            require(sizing.save(disk::snapshot(denied_digest, "resp-old"),
                                [&](auto& w) { return old.deliver(w); }, disk::publish).committed(), "missing older generation");
        }
        if (transient) require(sizing.save(response_a, [&](auto& w) { return export_a.deliver(w); }, disk::publish).committed(),
                               "could not size quota with the covered peer");
        storage.quota_bytes = ninfer::io::DurableDirectory::open_root(storage.root, false).tree_bytes() + 512;
    }
    sv::SessionCheckpointStore store(storage, identity, queue);
    const auto old = wrong_tag ? store.load(denied_digest).checkpoint : std::nullopt;
    struct UnpublishedRestore final : sv::CheckpointResponsesRestore {
        runtime::DurableImportResult commit(sv::OpenAIResponseStoreSnapshot, runtime::DurableEngineImport*) override {
            throw std::logic_error("restore of a missing response reached publication");
        }
    };
    auto service = std::make_shared<sv::SessionCheckpointService>(
        store,
        sv::SessionCheckpointBindings{
            .session_epoch = [](auto) { return DurableSessionEpoch{1}; },
            .export_session = [&](auto digest, auto, auto& writer, const auto&, auto) -> runtime::DurableExportResult {
                if (digest == disk::session) return export_a.deliver(writer);
                if (digest == disk::foreign && export_b) return export_b->deliver(writer);
                // The other legal closure really has a producer, awaiting a busy native placement.
                return {.reason = Reason::Capacity, .reclaim = {.host_shortage = runtime::DurableHostShortage::Busy}};
            },
            .publish_export = [](auto, auto, auto epoch, const auto& sync) { return disk::publish(epoch, sync); },
            .prepare_import = [](const auto&...) -> runtime::DurablePrepareResult {
                throw std::logic_error("restore of a missing response reached native import");
            },
            .response_stored = [](auto, auto) { throw std::logic_error("unexpected response publication"); },
            .response_deleted = [](auto, auto) { throw std::logic_error("unexpected response deletion"); },
            .engine_progress = [&] { return core.coordinator_progress_.load(); },
            .notify_engine = [&] {
                {
                    std::lock_guard lock(notify_mutex);
                    if (!coordinator) return;
                    coordinator->notified();
                    core.checkpoint_wake();
                    ++notices;
                    activity.release();
                }
                if (auto between = std::exchange(on_storage, {})) between();
            },
            .snapshot = [&](auto digest) -> std::optional<sv::OpenAIResponseStoreSnapshot> {
                if (auto* snapshot = response(digest)) return *snapshot;
                return {};
            },
            .latest_tag = [&](auto digest) -> std::optional<sv::SessionCheckpointBindings::OrderedTag> {
                if (auto* snapshot = response(digest))
                    return sv::SessionCheckpointBindings::OrderedTag{snapshot->latest_response_id,
                                                                    snapshot->records.back().publication_order};
                return {};
            },
            .session_digests = [&] { return std::vector{disk::session, disk::foreign}; },
            .publication = [&](auto digest, auto) {
                if (digest == held_digest) {
                    entered.release();
                    resume.acquire();
                    return Publication::Absent; // frees a slot without writing any bytes
                }
                return response(digest) ? Publication::Stored : Publication::Publishing;
            },
            .begin_restore = [](auto) { return std::make_unique<UnpublishedRestore>(); },
            .begin_delete = [](auto, auto) -> std::unique_ptr<sv::CheckpointResponsesDelete> {
                throw std::logic_error("unexpected response deletion");
            }},
        sv::SessionCheckpointServiceOptions{.principal_scope = disk::principal},
        [&](const Json& receipt) {
            if (receipt.at("state") == "abandoned") ++losses;
            if (pending_peer && receipt.at("reason") == "quota") pin_blocked.release();
            return false;
        },
        [] { return sv::AutomaticCheckpointQueue::Clock::time_point{}; });
    struct Disconnect {
        std::mutex& mutex;
        runtime::CheckpointPressure*& coordinator;
        ~Disconnect() { std::lock_guard lock(mutex); coordinator = nullptr; }
    } disconnect{notify_mutex, coordinator};
    struct Unblock {
        std::binary_semaphore& resume;
        bool held = true;
        void release() { if (std::exchange(held, false)) resume.release(); }
        ~Unblock() { release(); }
    } unblock{resume};
    pressure->handler(service);
    pressure->oracle(service);
    std::optional<Core::Submission> row;
    std::optional<sv::VerifiedSessionCheckpoint> covered;
    require(core.checkpoint_call(Core::CheckpointCall::Control, [&] {
        auto& cache = Access::catalog(core);
        Access::next_request(core);
        Access::install(core, std::move(pressure));
        publish_endpoint(f, cache, {a}, f.prompt(na,40), 1,
                         std::make_shared<runtime::CheckpointGate>(disk::session), tag, true);
        publish_endpoint(f, cache, {b}, f.prompt(nb,41), 2,
                         std::make_shared<runtime::CheckpointGate>(disk::foreign), tag, true);
        if (c) publish_endpoint(f, cache, {*c}, f.prompt(63,43), 3,
                                std::make_shared<runtime::CheckpointGate>(denied_digest), tag, true);
        if (mixed) {
            runtime::CheckpointPressure::Selection select(coordinator, 99, runtime::CheckpointPressure::Purpose::Admission);
            await([&] {
                const auto access = cache.permit({&a, 1}).access;
                require(access != runtime::CheckpointAccess::Protected, "could not seed a witnessed saved answer");
                return access == runtime::CheckpointAccess::Granted;
            }, "witnessed save did not settle");
            if (pending_peer) {
                if (transient) {
                    covered = store.load(disk::session).checkpoint;
                    require(bool(covered), "missing covered peer");
                } else require(service->erase(disk::session).erased && write_pin_target(store), "could not replace saved coverage");
                reader = store.load(pin_key).checkpoint;
                require(bool(reader), "unrelated reader did not pin quota");
                runtime::PressureCheckpointVictim peer{disk::foreign, tag};
                service->save_before_eviction({&peer, 1});
                require(pin_blocked.try_acquire_for(3s), "B never reached its reader-blocked refusal");
            } else {
                require(service->save(disk::foreign).at("committed") == true, "could not save the independently covered peer");
            }
        }
        std::array<std::string, 64> keys;
        std::array<runtime::PressureCheckpointVictim, 64> table;
        for (unsigned i = 0; i < table.size(); ++i) {
            const auto suffix = std::to_string(i);
            keys[i] = i == 0 ? held_digest : i == 1 && (!mixed || pending_peer) ? disk::foreign : std::string(64-suffix.size(), 'd') + suffix;
            table[i] = {keys[i], tag};
        }
        const auto occupied = std::span(table).first(explicit_save ? 1 : table.size());
        service->save_before_eviction(occupied);
        require(entered.try_acquire_for(3s) && std::ranges::all_of(occupied, [](const auto& v) {
                    return v.outcome == runtime::PressureCheckpointOutcome::Pending;
                }), "producer table was not filled behind the held save");
        if (mixed && !pending_peer) require(service->erase(disk::session).erased, "could not invalidate the saved answer at capacity");

        auto input = prepared(std::vector<TokenId>(three ? 383 : mixed ? 319 : 4, 42), false);
        const auto summary = input.summary();
        runtime::ResolvedRequestOptions request;
        request.execution.requested_output_tokens = 1;
        request.execution.allow_prefix_reuse = false;
        request.output.raw = true;
        row.emplace(core.submit(std::move(input), summary, 0, request, OutputConsumerMode::Aggregate, {}));
        const auto checks = checked.load();
        const auto before_read = reads.load();
        const auto verdict = verdicts.load();
        if (transient) readers->fill();
        if (wrong_tag) {
            // The live owner has a newer tag. Fail only the old generation's payload
            // descriptors, after its manifest can be authenticated.
            require(old && old->responses.latest_response_id == "resp-old", "lost older tag before consultation");
            static std::string unrelated;
            unrelated = "/" + old->generation;
            disk::hook.store(+[](disk::Fault op, std::string_view parent) {
                return op == disk::Fault::OpenDirectory && parent.ends_with(unrelated) ? EMFILE : 0;
            });
        }
        require(!Access::scan(core), "root fit before a live permission");
        if (explicit_save || recovers) {
            // Fence the single verifier (not the blocked save coordinator) after
            // each real admission scan. The empty tag needs no producer or proof.
            auto fence = [&](unsigned id) {
                runtime::CheckpointPressure::Selection select(coordinator, id, runtime::CheckpointPressure::Purpose::Admission);
                await([&] {
                    return coordinator->permit({{std::to_string(id), ""}}, true).access == runtime::CheckpointAccess::Protected;
                }, "admission verifier did not finish its pending consultation");
            };
            fence(101);
            if (recovers) {
                require(!Access::scan(core) && cache.waiting_for_checkpoint, "first queue-full read released a native victim");
                fence(102);
                require(!Access::scan(core) && cache.waiting_for_checkpoint &&
                        reads == before_read + 2 && checked == checks &&
                        f.s.valid_checkpoint(a) && f.s.valid_checkpoint(b),
                        "queue-full peer overrode the live quota-blocked producer");
                readers->drain();
                reader.reset();
                unblock.release();
                return;
            }
            const auto revision = service->terminal_revision().value();
            unsigned sampled = 0;
            on_storage = [&] {
                require(!Access::scan(core), "admission released an unverified explicit save");
                fence(102);
                require(!Access::scan(core) && cache.waiting_for_checkpoint, "admission did not repark on the queued save");
                sampled = notices.load();
                Access::clear_wake(core);
            };
            const auto saved = service->save(disk::session);
            on_storage = {};
            require(saved.at("committed") == true && sampled, "admission did not observe the in-between Pending answer");
            require(notices > sampled && service->terminal_revision() == revision + 1,
                    "N1: no answer wake after admission reparked on the explicit save");
            return; // actual bind, token, exact native retirement below, still holding the coordinator
        }
        await([&] { return verdicts > verdict; }, "no verifier verdict: admission parked without a producer");
        {
            runtime::CheckpointPressure::Selection select(coordinator, 100, runtime::CheckpointPressure::Purpose::Admission);
            const std::array closure{a,b,c.value_or(b)};
            const auto permission = cache.permit(std::span(closure).first(three ? 3 : mixed ? 2 : 1), true);
            require(permission.access == runtime::CheckpointAccess::Protected && permission.denied.size() == 1 &&
                    permission.denied.front().digest == (three ? denied_digest : disk::session) && permission.denied.front().tag == tag &&
                    permission.denied.front().endpoint && permission.denied.front().endpoint->publication_order == (three ? 3 : 1) &&
                    permission.denied.front().endpoint->current() && checked == checks + unsigned(mixed && !pending_peer),
                    "terminal closure failed to protect exactly the original witnessed victim");
        }
        cache.waiting_for_checkpoint = false;
        require(!Access::scan(core) && cache.waiting_for_checkpoint != mixed &&
                f.s.valid_checkpoint(a) && f.s.valid_checkpoint(b),
                "refusal did not reach the pending or isolated-capacity admission outcome");
        if (mixed) return;

        if (uncertain) {
            // The retained cut above was authoritative: no slot and no current.
            // A failed fsync during proof acquisition is not such a cut.
            disk::hook.store(+[](disk::Fault op, std::string_view name) {
                if (op == disk::Fault::AfterRename && name == "current")
                    disk::hook.store(+[](disk::Fault op, std::string_view path) {
                        return op == disk::Fault::Sync && path.ends_with(disk::session) ? EIO : 0;
                    });
                return 0;
            });
            const auto revision = service->terminal_revision();
            require(service->save(disk::session).at("committed") == false &&
                    fs::exists(disk::current(f.root / "store")) && service->terminal_revision() == revision &&
                    !Access::scan(core) && cache.waiting_for_checkpoint && f.s.valid_checkpoint(a),
                    "unconfirmed pointer reopened the retained absence");
        }
        // No retry is injected here: the real service callback must wake the Engine
        // and invalidate its retained refusal while the other closure is still pending.
        Access::clear_wake(core);
        const auto revision = service->terminal_revision().value();
        const auto notice = notices.load();
        if (event == ServiceEdge::Slot) {
            unblock.release();
            await([&] { return notices > notice; }, "reusable slot did not notify the Engine");
        } else {
            disk::hook.store(nullptr);
            if (event == ServiceEdge::Status) {
                require(service->status(disk::session).at("state") == "available", "status did not confirm proof");
            } else {
                const auto refused = service->restore(disk::session, "missing", disk::principal, true, true);
                require(refused.state == runtime::DurableImportState::IdentityMismatch &&
                        refused.reason == Reason::RequiredResponseMissing, "restore did not refuse the missing response");
            }
        }
        require(notices > notice && service->terminal_revision() == revision + 1,
                "the terminal fact did not wake the Engine and advance the refusal epoch");
    }), "could not drive real service admission");
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    bool refused = false;
    try {
        const auto result = row->wait(nullptr, CancellationView([&] { return std::chrono::steady_clock::now() >= deadline; }));
        require((!mixed || recovers) && result.generated_token_ids == std::vector<TokenId>{11},
                "terminal service wake did not finish the admitted root");
    } catch (const RequestError& error) {
        if (error.kind() != RequestErrorKind::Overloaded) throw;
        refused = true;
    }
    require(refused == (mixed && !recovers) && core.is_available(), "wrong final admission outcome");
    require(core.checkpoint_call(Core::CheckpointCall::Prepare, [&] {
        require(f.s.valid_checkpoint(a) == refused && f.s.valid_checkpoint(b) != recovers && !losses &&
                (!c || f.s.valid_checkpoint(*c)) && (!explicit_save || checked) && (!recovers || checked >= 3),
                "admission retired an unproved victim or failed to use the verified one");
        if (pending_peer && !recovers) {
            runtime::PressureCheckpointVictim peer{disk::foreign, tag};
            service->save_before_eviction({&peer, 1});
            require(reader && peer.outcome == runtime::PressureCheckpointOutcome::Pending, "refusal settled B before pin release");
        }
    }), "could not inspect native publication");
}

void dormant_cold_capture(std::shared_ptr<const q4::ModelDefinition> model,
                          const q4::WorkContract& spec, runtime::Executor<q4::ExecutionTypes>& executor,
                          bool hold_settlement) {
    // A Device fork costs more than capturing either short seed but less than
    // capturing the final prompt. Only the two seed continuations survive.
    auto options = plan(spec, std::make_shared<Rank>(), 3, 0, true);
    options.draft_context = LayoutRegion{.offset = 16, .bytes = 32, .alignment = 16};
    ObservedSession s(q4::prepare_session(model, options), executor);
    struct Instance {
        using ModelContract = ObservedModel;
        RawFrontend frontend;
        runtime::Executor<q4::ExecutionTypes>* executor;
        ObservedSession* session;
    } instance{{model->resources().text.tokenizer}, &executor, &s};
    EngineOptions engine_options;
    engine_options.max_context = spec.shape.max_context;
    engine_options.max_concurrency = spec.shape.max_concurrency;
    engine_options.context_cache.enabled = true;
    runtime::ContextMachineCostModel costs;
    costs.prefill.token_ns_q32 = runtime::kContextCostQ32One;
    costs.transfer[2].batch_ns = 64;
    std::binary_semaphore attempted{0};
    runtime::EngineCore<Instance> core(instance, engine_options, costs);
    const std::string digest(64, 'a'), final_digest(64, 'b');
    const auto submit = [&](unsigned n, TokenId id, std::string name = {}, unsigned output = 1) {
        auto prompt = prepared(std::vector<TokenId>(n, id));
        const auto summary = prompt.summary();
        runtime::ResolvedRequestOptions request;
        request.execution.requested_output_tokens = output;
        request.execution.allow_prefix_reuse = true;
        request.output.raw = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        return core.submit(std::move(prompt), summary, 0, request, OutputConsumerMode::Aggregate,
                           {}, deadline, std::move(name), "saved");
    };
    const auto finish = [](auto row, unsigned output = 1) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        const auto result = row.wait(nullptr, CancellationView([&] {
            return std::chrono::steady_clock::now() >= deadline;
        }));
        require(result.generated_token_ids == std::vector<TokenId>(output, 11),
                "generation did not finish without a named checkpoint proof");
    };
    finish(submit(24, 19, digest));
    auto gate = core.sessions_.get(digest);
    require(core.checkpoint_call(decltype(core)::CheckpointCall::Control, [&] {
        std::lock_guard publication(gate->publication);
        core.resolve_checkpoint_response(digest, "saved", true);
        require(gate->tag == "saved", "seed endpoint was not stored");
    }), "could not settle seed");
    finish(submit(8, 35));
    q4::CheckpointHandle named{}, unnamed{};
    require(core.checkpoint_call(decltype(core)::CheckpointCall::Prepare, [&] {
        auto points = s.recovery_points();
        require(points.size() == 2, "expected exactly two cold State images");
        for (const auto& p : points) {
            const auto m = s.checkpoint_metadata(p.handle);
            require(m.role == runtime::CheckpointRole::Continuation && s.checkpoint_state_on_device(p.handle),
                    "seed did not leave an independent Device continuation");
            (m.frontier == 24 ? named : unnamed) = p.handle;
        }
        require(s.valid_checkpoint(named) && s.valid_checkpoint(unnamed) && named != unnamed &&
                s.checkpoint_metadata(unnamed).frontier == 8, "missing cheaper second victim");
    }), "could not inspect cold victims");
    finish(submit(300, 41, final_digest, 2), 2);
    auto final_gate = core.sessions_.get(final_digest);
    require(core.checkpoint_call(decltype(core)::CheckpointCall::Prepare, [&] {
        require(s.valid_checkpoint(named) && !s.valid_checkpoint(unnamed) && gate->tag == "saved" &&
                std::ranges::any_of(s.recovery_points(), [&](const auto& p) {
                    const auto m = s.checkpoint_metadata(p.handle);
                    return m.role == runtime::CheckpointRole::InputReplay && m.frontier == 300;
                }), "optional capture did not use the independent unnamed victim");
        if (hold_settlement) {
            s.offered_release = &attempted;
        } else {
            std::lock_guard publication(final_gate->publication);
            core.resolve_checkpoint_response(final_digest, "saved", true);
        }
    }), "could not inspect completed capture");
    if (hold_settlement) {
        auto next = submit(8, 53);
        require(attempted.try_acquire_for(std::chrono::seconds(3)), "next root never attempted reclamation");
        require(core.checkpoint_call(decltype(core)::CheckpointCall::Control, [&] {
            require(s.recovery_points().size() == 3 && s.valid_checkpoint(named),
                    "root consumed a protected checkpoint before settlement");
            std::lock_guard publication(final_gate->publication);
            core.resolve_checkpoint_response(final_digest, "saved", false);
        }), "could not abandon provisional response");
        finish(std::move(next));
        require(core.checkpoint_call(decltype(core)::CheckpointCall::Prepare, [&] {
            require(s.valid_checkpoint(named) && gate->tag == "saved", "root consumed the stored endpoint");
        }), "could not inspect stored endpoint");
        return;
    }
    // No unnamed State remains. A required bind must reject just this request,
    // without parking for a proof or making the Engine unavailable.
    bool overloaded = false;
    try { finish(submit(8, 53)); }
    catch (const RequestError& error) { overloaded = error.kind() == RequestErrorKind::Overloaded; }
    require(overloaded && core.is_available(), "protected State did not produce a request-scoped refusal");
}

void unused_grant(Fixture& f) {
    auto first = f.bind(320, 19, 0);
    f.grant(first, 320);
    auto second = f.prompt(320, 31);
    auto source = f.s.inspect_source(second, {}).value();
    require(!f.s.assess_binding(second, {1}, source, nullptr, Kind::Prefill, 320).assessment.feasible(),
            "second root unexpectedly fit beside unused grant");
    f.s.release_units({&first, 1});
    auto next = f.bind(320, 31, 1);
    require(f.s.abort(next).status == runtime::ConsumeStatus::Consumed, "could not return sibling capacity");
    f.grant(first, 320);
    require(f.s.checkpoint_metadata(f.finish(first)).frontier == 320,
            "reissued grant lost its prompt frontier");
}

void service_handoff(Fixture& f) {
    struct Row {
        using SequenceHandle = q4::SequenceHandle;
        std::uint64_t id;
        unsigned admission_bypasses = 0;
    };
    runtime::Scheduler<Row> scheduler;
    auto row = std::make_shared<Row>(1);
    std::deque pending{row};
    scheduler.admitted(pending, *row, 1);
    auto seq = f.bind(4, 19, 0, {}, 2);
    scheduler.require_progress(row->id);
    f.grant(seq, 4);
    require(bool(f.s.start_prefill(seq)), "service owner could not start");
    auto progress = next<q4::PrefillProgress>(f.s);
    const runtime::CommitDecision accept{1};
    (void)f.s.commit(std::move(progress.pending.value()), {&accept, 1});
    (void)next<runtime::ExecutionComplete>(f.s);
    scheduler.served(row->id, scheduler.service_quantum_ns);
    bool handed_off = false;
    scheduler.handoff(false, false, [&] {
        // As in the Engine boundary: still resident, but compute already consumed the permit.
        f.s.release_units({&seq, 1});
        handed_off = true;
    }, [] {});
    const q4::ExecutionUnit decode{seq, Kind::Decode, 1};
    const runtime::RoundBudget budget{1};
    require(handed_off && f.s.decode_frontier(seq) == 4 && f.s.reserve_units({&decode, 1}) &&
            f.s.start_decode({&seq, 1}, {&budget, 1}), "resident could not continue after service handoff");
    auto batch = next<q4::PendingBatch>(f.s);
    const runtime::CommitDecision terminal{1, true};
    (void)f.s.commit(std::move(batch), {&terminal, 1});
    (void)next<runtime::ExecutionComplete>(f.s);
    require(f.s.checkpoint_metadata(f.s.finish(seq).checkpoint.value()).frontier == 5,
            "handoff changed the resident continuation");
}

void protected_endpoint(std::shared_ptr<const q4::ModelDefinition> model, const q4::WorkContract& spec,
                        runtime::Executor<q4::ExecutionTypes>& executor, std::string_view scenario) {
    using namespace std::chrono_literals;
    auto rank = std::make_shared<Rank>();
    // Too little Host space for a backup of the six-page endpoint. Partial lossless
    // demotion remains possible once the writer gives back its Device lease.
    const bool replacing = scenario == "replacement_stored" || scenario == "replacement_failed";
    const bool missing_callback = scenario == "settlement_expiry";
    const bool leased = scenario != "dormant_growth" && !replacing && !missing_callback;
    const bool growing = scenario != "leased_root";
    auto options = plan(spec, rank, 32, leased ? 4 * page_bytes : 0);
    ObservedSession s(q4::prepare_session(model, options), executor);
    struct Instance {
        using ModelContract = ObservedModel;
        RawFrontend frontend;
        runtime::Executor<q4::ExecutionTypes>* executor;
        ObservedSession* session;
    } instance{{model->resources().text.tokenizer}, &executor, &s};
    EngineOptions engine_options;
    engine_options.max_context = spec.shape.max_context;
    engine_options.max_concurrency = spec.shape.max_concurrency;
    engine_options.context_cache.enabled = true;
    if (missing_callback) engine_options.pending_timeout_ms = 750;
    std::binary_semaphore attempted{0};
    runtime::EngineCore<Instance> core(instance, engine_options, {});
    using Core = decltype(core);
    const auto submit = [&](unsigned count, TokenId id, unsigned output, std::string tag = {},
                            GenerationObservationOptions observation = {}) {
        const bool named = !tag.empty();
        auto prompt = prepared(std::vector<TokenId>(count, id), named);
        const auto summary = prompt.summary();
        runtime::ResolvedRequestOptions request;
        request.execution.requested_output_tokens = output;
        request.execution.allow_prefix_reuse = named;
        request.output.raw = true;
        return core.submit(std::move(prompt), summary, 0, request, OutputConsumerMode::Aggregate,
                           std::move(observation), {},
                           named ? std::string(64, 'a') : "", std::move(tag));
    };
    const std::vector<TokenId> single{11};
    const auto endpoint_gate = core.sessions_.get(std::string(64, 'a'));
    require(submit(350, 19, 1, "endpoint").wait(nullptr, {}).generated_token_ids == single,
            "named endpoint did not finish");
    if (missing_callback) {
        // This root fits, but its second token needs a page from the unsettled endpoint.
        // It is resident already: the fresh-request queue timeout cannot rescue it.
        require(core.checkpoint_call(Core::CheckpointCall::Prepare, [&] { s.offered_release = &attempted; }),
                "could not observe resident reclaim");
        bool started = false;
        auto row = submit(192, 40, 2, {}, {.first_token = [&](const auto&) { started = true; }});
        require(attempted.try_acquire_for(3s), "resident never attempted to reclaim the endpoint");
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        auto result = row.wait(nullptr, CancellationView([&] { return std::chrono::steady_clock::now() >= deadline; }));
        require(started && result.generated_token_ids == std::vector<TokenId>{11, 11},
                "resident growth never resumed after a missing response callback");
        require(core.checkpoint_call(Core::CheckpointCall::Control, [&] {
            std::lock_guard publication(endpoint_gate->publication);
            const auto epoch = endpoint_gate->observed();
            core.resolve_checkpoint_response(endpoint_gate->digest, "endpoint", true);
            require(endpoint_gate->tag.empty() && endpoint_gate->observed() == epoch,
                    "late store revived the expired response");
        }), "could not inspect expired response");
        return;
    }
    Core::CheckpointLease<q4::CheckpointExport> lease(core);
    require(core.checkpoint_call(Core::CheckpointCall::Prepare, [&] {
        auto gate = core.sessions_.get(std::string(64, 'a'));
        std::lock_guard publication(gate->publication);
        core.resolve_checkpoint_response(gate->digest, "endpoint", true);
        require(gate->tag == "endpoint", "finished checkpoint did not become the stored endpoint");
        if (!leased) return;
        std::vector<q4::CheckpointHandle> handles;
        for (const auto& point : s.recovery_points()) handles.push_back(point.handle);
        require(!s.can_place_host(s.checkpoint_export_host_requirements(handles)), "save did not require Device staging");
        lease.native.emplace(s.prepare_checkpoint_export(handles, limits, Memory::Device));
        lease.acquired();
        s.awaiting = &attempted;
    }), "could not prepare the named endpoint");

    if (replacing) {
        // Six pages in the stored endpoint, one in its disjoint replacement.
        // Only promoting the replacement can free room for the five-page root.
        const auto wait = [](auto& row) {
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            return row.wait(nullptr, CancellationView([&] { return std::chrono::steady_clock::now() >= deadline; }));
        };
        auto replacement = submit(32, 31, 1, "replacement");
        require(wait(replacement).generated_token_ids == single, "replacement did not finish");
        auto gate = core.sessions_.get(std::string(64, 'a'));
        const auto endpoint = [&](unsigned frontier) {
            for (const auto& p : s.recovery_points()) {
                const auto m = s.checkpoint_metadata(p.handle);
                if (m.role == runtime::CheckpointRole::Continuation && m.frontier == frontier)
                    return p.handle;
            }
            throw std::runtime_error("missing response continuation");
        };
        q4::CheckpointHandle old{}, newer{};
        require(core.checkpoint_call(Core::CheckpointCall::Prepare, [&] {
            old = endpoint(350);
            newer = endpoint(32);
            s.offered_release = &attempted;
        }), "could not inspect response continuations");
        auto blocked = submit(300, 40, 1);
        require(attempted.try_acquire_for(3s), "root never attempted reclamation");
        auto independent = submit(2, 55, 1);
        require(wait(independent).generated_token_ids == single, "independent work waited for replacement");
        const bool stored = scenario == "replacement_stored";
        require(core.checkpoint_call(Core::CheckpointCall::Control, [&] {
            require(core.snapshot().runtime.waiting_requests == 1 && gate->tag == "endpoint" &&
                    s.valid_checkpoint(old) && s.valid_checkpoint(newer),
                    "required root did not wait with both endpoints intact");
            std::lock_guard publication(gate->publication);
            core.resolve_checkpoint_response(gate->digest, "replacement", stored);
        }), "could not settle replacement");
        if (stored) {
            require(wait(blocked).generated_token_ids == single, "root failed after replacement");
        } else {
            bool overloaded = false;
            try { (void)wait(blocked); }
            catch (const RequestError& error) { overloaded = error.kind() == RequestErrorKind::Overloaded; }
            require(overloaded && core.is_available(), "failed replacement did not bound the refusal to the root");
        }
        require(core.checkpoint_call(Core::CheckpointCall::Prepare, [&] {
            require(gate->tag == (stored ? "replacement" : "endpoint") &&
                    s.valid_checkpoint(stored ? newer : old), "settlement lost the stored endpoint");
        }), "could not inspect settled ownership");
        return;
    }
    if (!leased) {
        bool started = false, overloaded = false;
        auto row = submit(192, 40, 2, {}, {.first_token = [&](const auto&) { started = true; }});
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        try { (void)row.wait(nullptr, CancellationView([&] { return std::chrono::steady_clock::now() >= deadline; })); }
        catch (const RequestError& error) { overloaded = error.kind() == RequestErrorKind::Overloaded; }
        require(started && overloaded && submit(2, 55, 1).wait(nullptr, {}).generated_token_ids == single,
                "unserviceable growth did not fail just the resident request");
        return;
    }

    Rank::Barrier barrier;
    rank->barrier = &barrier;
    Writer out;
    auto writer = std::async(std::launch::async, [&] { return lease.native->write(out); });
    barrier.accepted.wait();
    Core::Submission blocked;
    try {
        blocked = growing ? submit(192, 40, 2) : submit(350, 40, 1);
        require(attempted.try_acquire_for(3s), "did not exhaust native reclaim while writer held the arena");
        if (!growing)
            require(submit(2, 55, 1).wait(nullptr, {}).generated_token_ids == single,
                    "smaller independent root did not finish during writer hold");
        require(core.checkpoint_call(Core::CheckpointCall::Control, [] {}), "lease-dependent shortage killed worker");
    } catch (...) {
        barrier.resume.count_down();
        writer.wait();
        throw;
    }
    barrier.resume.count_down();
    require(writer.get().frontier_tokens == 350, "pending work damaged the leased endpoint");
    lease.retire();
    require(blocked.wait(nullptr, {}).generated_token_ids == std::vector<TokenId>(growing ? 2 : 1, 11),
            "waiting request did not run correctly after lease retirement");
}

void shared_tail_permit(Fixture& f, Memory route) {
    auto point=f.seed(19);
    if (route == Memory::Host) {
        require(f.s.start_checkpoint_export_host_copy({&point,1}, false) == runtime::ContextStart::Started,
                "could not stage Host route");
        while (f.s.has_context_operation()) (void)f.s.poll();
    }
    Writer before;
    f.lease(point,route).write(before);
    auto independent=f.bind(3,32,0);
    auto sibling=f.bind(4,19,1,point);
    f.grant(independent,3);
    f.grant(sibling,1); // piggyback permit on a non-aligned tail, zero additional pages
    try {
        auto lease=f.lease(point,route);
        // A false grant used to throw from the write while this real lease was live.
        (void)f.finish(sibling);
        throw std::runtime_error("conflicting export was not refused");
    } catch(const codec::Error& e) { require(e.reason==DurableReason::TransactionBusy,"wrong conflict refusal"); }
    auto advanced=f.finish(sibling);
    require(f.s.checkpoint_metadata(advanced).frontier==4,"issued sibling grant lost");
    auto later = f.bind(5,19,1,advanced);
    auto lease=f.lease(point,route);
    Writer after;
    f.during_io([&]{lease.write(after);}, [&]{
        (void)f.finish(independent); // the unrelated grant survived the borrow
        f.grant(later,1);            // a grant issued under the borrow pays for COW
        auto end=f.finish(later);
        require(f.s.checkpoint_metadata(end).frontier==5,"re-priced prefill did not advance");
    });
    require(after.inventory==before.inventory,"saved prefix changed during sibling prefill");
}

void cancel_capture_retry(Fixture& f) {
    auto victim = f.seed(19);
    const std::array members{f.bind(5, 31, 0), f.bind(3, 32, 1, {}, 4)};
    const std::array grants{runtime::PrefillGrant{2}, runtime::PrefillGrant{3}};
    f.grant(members[0], 2);
    f.grant(members[1], 3);
    const auto capture = f.s.prepare_capture(members[1]);
    require(capture && !capture->reserved, "piggyback unexpectedly has spare State");
    f.s.skip_capture(members[1]);
    require(bool(f.s.start_prefill(members, grants)), "piggyback did not enter the packed batch");
    auto progress = next<q4::PrefillProgress>(f.s);
    const std::array decisions{runtime::CommitDecision{}, runtime::CommitDecision{.accepted_tokens = 1}};
    const auto committed = f.s.commit(std::move(progress.pending.value()), decisions);
    require(!committed.rows[1].capture_ready && f.s.retry_capture(members[1]),
            "missing native retry at the skipped prompt frontier");
    (void)next<runtime::ExecutionComplete>(f.s);
    auto retry = f.s.prepare_capture(members[1]);
    require(retry && !retry->reserved, "retry no longer needs victim permission");

    struct Pending final : runtime::PressureCheckpointHandler {
        std::latch consulted{1};
        bool allows_pressure_loss() const noexcept override { return false; }
        void save_before_eviction(std::span<runtime::PressureCheckpointVictim>) noexcept override {
            consulted.count_down(); // default outcome remains Pending
        }
        runtime::PressureCheckpointOutcome invalidate_saved(std::string_view, std::string_view) noexcept override {
            return runtime::PressureCheckpointOutcome::Settled;
        }
    };
    auto handler = std::make_shared<Pending>();
    runtime::CheckpointPressure pressure([](auto&, const auto&) { return ProofStatus::Rejected; }, [] {});
    pressure.handler(handler);
    runtime::ResourceManager<q4::RuntimeTypes> cache(true, {});
    cache.pressure = &pressure;
    auto original = f.prompt(3, 19);
    auto root = cache.candidates(f.s, original).back();
    const auto owner = cache.adopt(f.s, root, original, 1, false);
    cache.publish(f.s, owner, victim);
    cache.finish(f.s, owner, original, 1);
    auto gate = std::make_shared<runtime::CheckpointGate>(std::string(64, 'a'));
    cache.finished_candidate(owner, gate, "saved");
    cache.resolve_candidate(gate->digest, "saved", true);
    runtime::CheckpointPressure::Selection selection(&pressure, 2, runtime::CheckpointPressure::Purpose::Capture);
    auto reserved_victim = cache.try_destructive({&victim, 1}, [&] {
        return f.s.prepare_capture(members[1], {&victim, 1}, runtime::CaptureStorage::Device)->reserved;
    });
    require(!reserved_victim, "unsettled capture was licensed");
    handler->consulted.wait();
    struct Row {
        using SequenceHandle = q4::SequenceHandle;
        std::uint64_t id;
        std::optional<SequenceHandle> sequence;
        std::optional<runtime::LaneId> lane;
        bool capture_pending;
    };
    std::array<std::shared_ptr<Row>, 2> slots{{{}, std::make_shared<Row>(
        Row{2, members[1], runtime::LaneId{1}, true})}};
    const std::array<std::uint64_t, 2> cancelled{0, 2};
    runtime::Scheduler<Row>::cancel_active(slots, cancelled, f.s, [&](const auto& row) {
        require(!row->capture_pending && f.s.abort(*row->sequence).status == runtime::ConsumeStatus::Consumed,
                "unstarted retry was not dropped before abort");
        slots[1].reset();
    });
    require(!slots[1] && f.s.valid_checkpoint(victim), "Pending pressure blocked terminal cancellation");
    auto replacement = f.bind(2, 33, 1, {}, 4);
    require(f.s.abort(members[0]).status == runtime::ConsumeStatus::Consumed, "primary did not release State");
    f.grant(replacement, 2);
    const auto reserved = f.s.prepare_capture(replacement);
    require(reserved && reserved->reserved && f.s.start_prefill(replacement),
            "replacement row could not use the released State");
    auto start = next<q4::PrefillProgress>(f.s);
    if (start.pending) {
        const runtime::CommitDecision keep{.accepted_tokens = 1};
        (void)f.s.commit(std::move(*start.pending), {&keep, 1});
    }
    while (f.s.execution_pending(replacement)) (void)f.s.poll();
    require(f.s.start_capture(replacement) == runtime::ContextStart::Started, "capture was not submitted");
    slots[1] = std::make_shared<Row>(Row{3, replacement, runtime::LaneId{1}, true});
    const std::array<std::uint64_t, 2> cancel_replacement{0, 3};
    runtime::Scheduler<Row>::cancel_active(slots, cancel_replacement, f.s, [](const auto&) {
        throw std::logic_error("submitted capture aborted before native retirement");
    });
    require(next<q4::ContextProgress>(f.s).published &&
            f.s.abort(replacement).status == runtime::ConsumeStatus::Consumed,
            "submitted capture did not drain on the reused lane");
}

void compaction(Fixture& f,bool importing) {
    // Eight single-page endpoints: two blocks of four State images and eight KV blocks.
    std::array<q4::CheckpointHandle,8> points;
    for(unsigned i=0;i<points.size();++i) points[i]=f.seed(31+i);
    for(auto i:{1,2,3,5,6}) require(f.s.release_checkpoint(points[i]),"could not fragment arena");
    auto set=f.save(points[0]);
    auto big=f.prompt(384,70);
    auto source=f.s.inspect_source(big,{});
    auto start=[&] { return f.s.start_binding(big,{1},*source,nullptr,Kind::Prefill,384); };
    require(f.s.assess_binding(big,{1},*source,nullptr,Kind::Prefill,384).assessment.requires_maintenance(),
            "request does not need a block relocation");
    auto held=[&] {
        require(start().assessment.waiting(),"fragmented binding did not wait for checkpoint retirement");
        auto independent=f.bind(2,23,0);
        (void)f.s.abort(independent);
        while(f.s.has_context_operation()) (void)f.s.poll();
    };
    if(importing) {
        auto op=f.s.prepare_checkpoint_import(std::move(set),limits);
        Reader reader(f.root);
        (void)codec::read_index(reader,limits);
        f.during_io([&]{op.fill(reader);},held);
    } else {
        auto op=f.lease(points[0]);
        Writer out;
        f.during_io([&]{op.write(out);},held);
    }
    require(bool(start()),"binding did not resume after retirement");
    auto progress=next<q4::ContextProgress>(f.s);
    if (!progress.complete) progress=next<q4::ContextProgress>(f.s);
    require(progress.published && progress.sequence.has_value(),"relocated binding did not publish");
}

void release_then_compact(Fixture& f) {
    std::array<q4::CheckpointHandle,8> points;
    for (unsigned i = 0; i < points.size(); ++i) points[i] = f.seed(31+i);
    for (auto i : {1,3,5,6}) require(f.s.release_checkpoint(points[i]), "could not fragment Device arena");
    // Only endpoint 2 is offered to the policy. Removing it leaves the geometry of
    // the direct-compaction case; committing that tentative loss cannot yet admit.
    runtime::ResourceManager<q4::RuntimeTypes> cache(true, {});
    auto original = f.prompt(3, 33);
    auto root = cache.candidates(f.s, original).back();
    auto owner = cache.adopt(f.s, root, original, 1, false);
    cache.publish(f.s, owner, points[2]);
    cache.finish(f.s, owner, original, 1);
    auto big = f.prompt(384, 70);
    auto source = f.s.inspect_source(big, {});
    auto start = [&] { return f.s.start_binding(big, {0}, *source, nullptr, Kind::Prefill, 384); };
    auto need = start().assessment;
    require(need.status == ctx::ContextAvailability::NeedsReclaim, "fixture did not require a release");
    {
        auto lease = f.lease(points[0]);
        Writer writer;
        f.during_io([&] { lease.write(writer); }, [&] {
            auto plan = f.s.plan_releases({&points[2], 1}, {}, need.demand);
            auto selected = plan.inventory->select();
            auto probe = selected.probe({&points[2], 1});
            require(f.s.assess(need.demand, selected.released()).waiting(), "tentative release did not require relocation");
            require(cache.reclaim(f.s, need) == runtime::ReclaimProgress::Deferred && f.s.valid_checkpoint(points[2]),
                    "projected relocation became a dead end or consumed its tentative victim");
        });
    }
    require(cache.reclaim(f.s, need) == runtime::ReclaimProgress::Changed && !f.s.valid_checkpoint(points[2]) &&
            start(), "retirement did not unlock release and compaction");
    auto progress = next<q4::ContextProgress>(f.s);
    if (!progress.complete) progress = next<q4::ContextProgress>(f.s);
    require(progress.published && progress.sequence, "relocated root failed to publish");
    f.grant(*progress.sequence, 384);
    require(f.s.checkpoint_metadata(f.finish(*progress.sequence)).frontier == 384, "relocated root did not finish");
}

void superseded_writer_forks(Fixture& f) {
    runtime::ResourceManager<q4::RuntimeTypes> cache(true, runtime::generic_context_machine_cost_model());
    auto gate = std::make_shared<runtime::CheckpointGate>(std::string(64, 'a'));
    const auto publish = [&](TokenId id, unsigned order, const char* tag) {
        auto seq = f.bind(64, id, 0);
        f.grant(seq, 64);
        auto point = f.finish(seq);
        auto base = f.prompt(64, id);
        auto root = cache.candidates(f.s, base).back();
        auto owner = cache.adopt(f.s, root, base, order, false);
        cache.publish(f.s, owner, point);
        cache.finish(f.s, owner, base, order);
        cache.finished_candidate(owner, gate, tag);
        cache.resolve_candidate(gate->digest, tag, true);
        return point;
    };
    auto old = publish(19, 1, "old");
    {
        auto lease = f.lease(old);
        Writer writer;
        f.during_io([&] { lease.write(writer); }, [&] {
            auto current = publish(37, 2, "new");
            auto base = f.prompt(65, 19);
            auto choice = cache.candidates(f.s, base).front();
            require(choice.source.checkpoint == old, "old prefix was not selected");
            require(bool(f.s.start_binding(base, {0}, choice.source, nullptr, Kind::Prefill, 65)),
                    "old prefix could not fork during writer hold");
            auto p = next<q4::ContextProgress>(f.s);
            auto owner = cache.adopt(f.s, choice, base, 3, false, p.private_points, p.retired_checkpoints);
            require(f.s.abort(*p.sequence).status == runtime::ConsumeStatus::Consumed, "fork cancellation failed");
            cache.abandon(f.s, owner);
            require(f.s.valid_checkpoint(old) && cache.export_points(*gate) == std::vector{current},
                    "cancelled fork consumed the writer or its replacement");
        });
    }
    require(cache.erase(f.s, old), "superseded source was not reclaimable after writer retirement");
}

void address_pin(const ctx::ContextDirectorySpec& spec) {
    ctx::ContextDirectory d(spec);
    auto& states=d.states();
    std::vector<ctx::StateId> all;
    for(unsigned i=0;i<40;++i) all.push_back(states.reserve_destination().value());
    for(unsigned i=0;i<all.size();i+=2) require(states.release(all[i]),"fragmentation failed");
    ctx::ContextDemand big,small;
    big.add_history(0,1,Memory::Device,{0},1);
    small.add_state({.count=1,.logical_count=1});
    require(d.assess(big).requires_maintenance(),"common placement does not require relocation");
    {
        auto pin=d.pin_addresses();
        auto blocked=d.reserve(big);
        require(!blocked && blocked.assessment.waiting(),"address pin admitted compaction");
        auto ready=d.reserve(small);
        require(ready && ready.reservation->ready(),"address pin stalled independent placement");
    }
    auto retry=d.reserve(big);
    require(retry && !retry.reservation->ready(),"address release did not allow relocation");
}

class BarrierReader : public Reader {
public:
    using Reader::Reader;
    mutable std::latch accepted{1}, resume{1};
    mutable unsigned state_reads=0;
    bool read_file(std::string_view path,std::uint64_t pos,std::span<std::byte> dst) const override {
        if(path=="engine/state/0.bin" && !state_reads++) {
            require(dst.size()<state_bytes,"fixture needs a multi-window State record");
            accepted.count_down(); resume.wait();
        }
        return Reader::read_file(path,pos,dst);
    }
};

template<class Fill, class Cancel> void cancel_read(BarrierReader& in, Fill fill, Cancel cancel) {
    auto done=std::async(std::launch::async,[&] {
        try { fill(); }
        catch(const codec::Error& e) { return e.reason; }
        return DurableReason::None;
    });
    in.accepted.wait();
    cancel();
    in.resume.count_down();
    require(done.get()==DurableReason::Cancelled && in.state_reads==1,
            "cancelled import issued another read in the accepted State record");
}

void import_cancel(Fixture& f,bool common) {
    auto set=f.save(f.seed(42));
    BarrierReader in(f.root);
    (void)codec::read_index(in,limits);
    if(common) {
        ctx::ContextDirectory d(f.options.context);
        ctx::PrefixStore prefixes(d.metadata_budget());
        std::stop_source stop;
        {
            auto op=codec::prepare_import(d,prefixes,q4::prefix_domain(f.options.shape),std::move(set),
                                          *f.options.checkpoint_layout,{{{0,8}}},limits);
            auto io=f.rank->borrow(limits.staging_bytes);
            cancel_read(in,[&]{op.fill(in,*io,io->window(),stop.get_token());},[&]{stop.request_stop();});
        }
        require(!d.states().occupied() && !d.pool(0).pages().occupied(),"cancelled fill retained records");
    } else {
        auto op=f.s.prepare_checkpoint_import(std::move(set),limits);
        cancel_read(in,[&]{op.fill(in);},[&]{op.cancel();});
        require(!f.s.commit_import(op),"cancelled fill published");
    }
}
}

void durable_admission(std::string_view name,const char* root,std::shared_ptr<const q4::ModelDefinition> model,
                       const q4::WorkContract& spec,runtime::Executor<q4::ExecutionTypes>& executor) {
    constexpr unsigned jobs = runtime::kDurableMaxPoints;
    if (name == "export_copy_progress") {
        for (auto poll : {CopyPoll::Automatic, CopyPoll::Explicit}) {
            Fixture f(root, model, spec, executor);
            export_copy_progress(poll, f, model, spec, executor);
        }
        return;
    }
    for (const auto& [test, poll] : std::array{
             std::pair{"export_copy_prefill", CopyPoll::Prefill},
             std::pair{"export_copy_shared_release", CopyPoll::SharedRelease},
             std::pair{"export_copy_folded_release", CopyPoll::FoldedRelease},
             std::pair{"export_copy_cancelled", CopyPoll::Cancelled}}) {
        if (name == test) {
            Fixture f(root, model, spec, executor);
            export_copy_progress(poll, f, model, spec, executor);
            return;
        }
    }
    for (const auto& [test, event] : std::array{
             std::pair{"service_slot_reopens", ServiceEdge::Slot},
             std::pair{"service_explicit_settles", ServiceEdge::Explicit},
             std::pair{"service_mixed_pending", ServiceEdge::MixedPending},
             std::pair{"service_transient_pending", ServiceEdge::TransientPending},
             std::pair{"service_transient_pending_denial", ServiceEdge::MixedDenial},
             std::pair{"service_wrong_tag_pending", ServiceEdge::WrongTag},
             std::pair{"service_status_reopens", ServiceEdge::Status},
             std::pair{"service_invalidated_full", ServiceEdge::InvalidateFull},
             std::pair{"service_restore_reopens", ServiceEdge::RefusedRestore}}) {
        if (name == test) {
            service_admission(event, root, model, spec, executor);
            return;
        }
    }
    if (name == "resident_pause_before_permission" || name == "untagged_resident_replay") {
        resident_pause_before_permission(name == "resident_pause_before_permission", root, model, spec, executor);
        return;
    }
    if (name == "terminal_scan_beyond_capacity") {
        admission_history(root, model, spec, executor, jobs+1, Alternative::Unnamed, 0, Progress::None);
        return;
    }
    if (name == "exhausted_scan_beyond_capacity" || name == "spent_ready_handoff" ||
        name == "spent_frozen_handoff" || name == "spent_publication_handoff" ||
        name == "spent_queued_initial" || name == "spent_queued_guard" || name == "spent_queued_mixed") {
        const auto recovery = name == "spent_ready_handoff" ? ScanRecovery::Younger :
                              name == "spent_frozen_handoff" ? ScanRecovery::Frozen :
                              name == "spent_queued_initial" ? ScanRecovery::QueuedInitial :
                              name == "spent_queued_guard" ? ScanRecovery::QueuedGuard :
                              name == "spent_queued_mixed" ? ScanRecovery::QueuedMixed :
                              name == "spent_publication_handoff" ? ScanRecovery::Publication : ScanRecovery::None;
        exhausted_scan(recovery, root, model, spec, executor);
        return;
    }
    if (name == "live_revocation_before_pending") {
        admission_history(root, model, spec, executor, 1, Alternative::PinnedQuota, 101, Progress::None);
        return;
    }
    if (name == "admission_wake_geometries") {
        for (bool scoped : {false, true}) {
            for (unsigned n : {1U, jobs, jobs+1}) {
                admission_history(root, model, spec, executor, n, Alternative::PinnedQuota, 0, Progress::Proof, scoped);
                admission_history(root, model, spec, executor, n, Alternative::Callback, 0, Progress::Store, scoped);
            }
            admission_history(root, model, spec, executor, jobs+1, Alternative::Exact, 0, Progress::None, scoped);
            admission_history(root, model, spec, executor, 2, Alternative::PinnedQuota, 0, Progress::ReplaceOracle, scoped);
            admission_history(root, model, spec, executor, 2, Alternative::PinnedQuota, 0, Progress::Proof, scoped, true);
            admission_history(root, model, spec, executor, 2, Alternative::Callback, 0, Progress::Store, scoped, true);
        }
        for (auto alternative : {Alternative::PinnedQuota, Alternative::Callback}) {
            admission_history(root, model, spec, executor, 2, alternative, 101, Progress::None);
            admission_history(root, model, spec, executor, 2, alternative, 99, Progress::Retire);
        }
        admission_history(root, model, spec, executor, 2, Alternative::Unnamed, 99, Progress::None);
        return;
    }
    if (name == "shared_tail_settlement") {
        shared_tail_geometry(root, std::move(model), spec, executor, 3, 4, true);
        return;
    }
    if (name == "settled_source_takeover") {
        takeover_geometry(root, std::move(model), spec, executor, 3, true, true);
        return;
    }
    if (name == "settled_pressure_refusal") {
        pressure_geometry(root, std::move(model), spec, executor, 5, true, true);
        return;
    }
    if (name == "exhausted_read_settlement") {
        for (bool related : {true, false})
            pressure_geometry(root, model, spec, executor, 5, related, true, Peer::None, true);
        return;
    }
    if (name == "settled_takeover_younger_waiter") {
        takeover_geometry(root, std::move(model), spec, executor, 3, true, true, 101);
        return;
    }
    if (name == "settled_mixed_exact_proof" || name == "unrelated_settlement_alternative") {
        bool mixed = name == "settled_mixed_exact_proof";
        pressure_geometry(root, std::move(model), spec, executor, 3, mixed, true,
                          mixed ? Peer::Exact : Peer::Unnamed);
        return;
    }
    if (name == "native_settlement_geometries") {
        native_settlement_geometries(root, std::move(model), spec, executor);
        return;
    }
    if (name == "import_nonfinite_draft") {
        Fixture f(root, std::move(model), spec, executor, 32, arena, true);
        const auto point = f.seed('A');
        for (auto offset : {22, 32}) {
            auto& device = f.rank->memory.at(static_cast<unsigned>(Memory::Device));
            std::ranges::fill(device, std::byte{});
            for (std::size_t base = 0; base < device.size(); base += state_bytes) {
                device[base + offset] = offset == 22 ? std::byte{0x80} : std::byte{};
                device[base + offset + 1] = offset == 22 ? std::byte{0x7f} : std::byte{0x7c};
            }
            const auto set = f.save(point);
            const auto rejects_state = [&](auto read) {
                try { Reader reader(root); (void)codec::read_index(reader, limits); read(reader); }
                catch (const codec::Error& e) {
                    require(e.reason == DurableReason::InvalidIndex, "wrong checkpoint refusal");
                    return;
                }
                throw std::runtime_error("accepted non-finite draft checkpoint payload");
            };
            rejects_state([&](auto& reader) { f.s.validate_checkpoint_import(set, reader, limits); });
            auto op = f.s.prepare_checkpoint_import(set, limits);
            rejects_state([&](auto& reader) { op.fill(reader); });
            require(!f.s.commit_import(op), "failed restore published a checkpoint");
        }
        return;
    }
    if (name == "dormant_cold_capture" || name == "response_settlement") {
        dormant_cold_capture(std::move(model), spec, executor, name == "response_settlement");
        return;
    }
    if (name == "leased_root" || name == "leased_growth" || name == "dormant_growth" ||
        name == "replacement_stored" || name == "replacement_failed" || name == "settlement_expiry") {
        protected_endpoint(std::move(model), spec, executor, name);
        return;
    }
    if (name == "release_then_compact") {
        Fixture f(root, std::move(model), spec, executor, 32, 0);
        release_then_compact(f);
        return;
    }
    if(name=="shared_tail_permit") {
        for (auto route : {Memory::Device, Memory::Host}) {
            Fixture f(root,model,spec,executor);
            shared_tail_permit(f,route);
        }
        return;
    }
    if (name == "cancel_capture_retry") {
        Fixture f(root, std::move(model), spec, executor, 3);
        cancel_capture_retry(f);
        return;
    }
    Fixture f(root,std::move(model),spec,executor);
    if (name == "unused_grant") unused_grant(f);
    else if (name == "service_handoff") service_handoff(f);
    else if(name=="export_compaction" || name=="import_compaction") compaction(f,name=="import_compaction");
    else if(name=="superseded_writer_forks") superseded_writer_forks(f);
    else if(name=="import_cancel" || name=="codec_cancel") import_cancel(f,name=="codec_cancel");
    else if(name=="address_pin") {
        auto geometry=f.options.context;
        geometry.state.logical_capacity=64;
        address_pin(geometry);
    } else throw std::runtime_error("unknown checkpoint regression");
}
