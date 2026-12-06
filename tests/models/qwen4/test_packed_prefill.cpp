#include "artifact/fixture.h"
#include "models/common/qwen/frontend/test_access.h"
#include "models/qwen4/definition.h"
#include "models/qwen4/runtime_types.h"
#include "models/qwen4/session/planning.h"
#include "models/qwen4/session/session.h"
#include "models/qwen4/startup.h"
#include "models/qwen4/work.h"
#include "ops/reduction/finite_storage.h"
#include "ops/kv_cache/context_materialize/representation.h"
#include "runtime/engine/engine_core.h"
#include "runtime/executor/execution_pool.h"
#if NINFER_ENABLE_DISTRIBUTED
#    include "models/qwen4/wire.h"
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cuda_fp16.h>
#include <deque>
#include <iostream>
#include <numeric>

void durable_admission(std::string_view, const char*, std::shared_ptr<const ninfer::models::qwen4::ModelDefinition>,
                      const ninfer::models::qwen4::WorkContract&,
                      ninfer::runtime::Executor<ninfer::models::qwen4::ExecutionTypes>&);

namespace {
using namespace ninfer;
namespace q4 = models::qwen4;
namespace rt = runtime;
using test::artifact_fixture::rejects;
using test::artifact_fixture::require;
constexpr std::uint32_t batch = 4, chunk = 12;

q4::WorkContract contract() {
    return {{.max_context     = 128,
             .max_concurrency = batch,
             .prefill_chunk   = chunk,
             .draft_tokens    = 0,
             .kv_storage      = KvCacheStorage::BFloat16,
             .purpose         = EnginePurpose::Generation,
             .context_cache   = true},
            257,
            257,
            false,
            false,
            128,
            std::make_shared<const models::BatchExecutionPlan>(
                models::make_batch_execution_spec(batch, 1, false))};
}

void work_contract() {
    const auto spec = contract();
    q4::ForwardWork forward;
    forward.sample = q4::SampleKind::FirstToken;
    forward.rows.resize(batch);
    for (std::uint32_t b = 0; b < batch; ++b) {
        auto& row      = forward.rows[b];
        row.member     = {{b + 1, 1}, {{b}, 1}};
        row.states     = {{0, {b * 512, b * 512 + 256}}, {1, {b * 1024, b * 1024 + 512}}};
        row.main_table = {0, b, 1};
    }
    forward.rows[0].ids            = {1, 2, 3};
    forward.rows[0].rope_positions = {0, 1, 2, 3, 4, 5, 6, 7, 8};
    forward.rows[0].sample = forward.rows[0].constrained = true;
    forward.rows[1].ids.assign(8, 80);
    forward.rows[2].sample        = true;
    forward.rows[2].main_frontier = 9;
    forward.rows[3].ids           = {11};
    forward.prefetch =
        q4::PlePrefetch{forward.rows[1].member, 8, {80, 80}, std::vector<TokenId>(chunk, 81)};
    q4::Work work{{}, forward};
    q4::plan_work_batch(work, *spec.batches);
    spec.validate(work, rt::FrameKind::Compute);
    ExecutionCounters counters;
    counters.observe({q4::ExecutionTypes::describe_work(work), {}, {}});
    require(counters.units == 1 && counters.rows == batch && counters.input_tokens == chunk &&
                counters.scheduled_positions == chunk,
            "prefill counters lost the packed row or token count");

    const rt::DecisionRequest request{.vocabulary = spec.public_tokens, .rows = {{0, {}}}};
    rt::DecisionInput input{.rows = {{0, 1, 0, std::vector<std::uint32_t>(9, ~0U)}}};
    spec.validate(work, request, input);
    auto result = q4::ComputeResult{
        {{.processed = 3, .tokens = {5}}, {.processed = 8}, {.tokens = {6}}, {.processed = 1}}};
    q4::Commit commit;
    for (const auto& row : forward.rows) commit.rows.push_back({row.member, row.states});
    commit.rows[0].accepted = 1;
    commit.rows[1].accepted = 8;
    commit.rows[2].accepted = 1;
    commit.rows[3].terminal = commit.rows[3].cancelled = true;
    spec.validate(work, result, commit);
#if NINFER_ENABLE_DISTRIBUTED
    for (auto rank : {0U, 1U}) {
        q4::VisionInputBindings vision;
        distributed::wire::Encoder work_out, commit_out;
        q4::encode_work(work_out, work, vision, rank);
        q4::encode_commit(commit_out, commit, rank);
        const auto work_bytes   = std::move(work_out).take();
        const auto commit_bytes = std::move(commit_out).take();
        const auto capacity     = spec.payload_capacity(2);
        require(work_bytes.size() <= capacity.compute_work &&
                    commit_bytes.size() <= capacity.commit,
                "packed prefill exceeded its wire reservation");
        distributed::wire::Decoder work_in(work_bytes), commit_in(commit_bytes);
        const auto decoded = q4::decode_work(work_in, vision);
        const auto adopted = q4::decode_commit(commit_in);
        work_in.finish();
        commit_in.finish();
        spec.validate(decoded, rt::FrameKind::Compute);
        spec.validate(decoded, request, input);
        spec.validate(decoded, result, adopted);
        const auto& op = std::get<q4::ForwardWork>(decoded.operation);
        require(op.prefetch && op.prefetch->member.sequence == forward.rows[1].member.sequence &&
                    op.prefetch->ids == forward.prefetch->ids,
                "wire lost the nonprimary prefetch");
        for (std::size_t b = 0; b < op.rows.size(); ++b) {
            const auto& before = forward.rows[b];
            const auto& after  = op.rows[b];
            require(after.ids == before.ids && after.rope_positions == before.rope_positions &&
                        after.sample == before.sample && after.constrained == before.constrained &&
                        after.states.at(rank).source == before.states.at(rank).source,
                    "wire changed a packed row");
        }
    }
#endif
    const auto reject_work = [&](auto mutate, const char* message) {
        auto invalid = work;
        mutate(std::get<q4::ForwardWork>(invalid.operation));
        rejects<std::invalid_argument>([&] { spec.validate(invalid, rt::FrameKind::Compute); },
                                       message);
    };
    reject_work([](auto& w) { w.rows[1].ids.push_back(0); }, "accepted excess packed tokens");
    reject_work([](auto& w) { w.rows[1].constrained = true; }, "masked an unsampled row");
    reject_work([](auto& w) { w.rows[2].main_frontier = 0; }, "sampled an empty root");
    reject_work([](auto& w) { w.rows[2].sample = false; }, "accepted an unsampled empty row");
    reject_work([](auto& w) { w.sample = q4::SampleKind::None; }, "lost its sample purpose");
    reject_work([](auto& w) { w.prefetch->frontier++; }, "accepted a mismatched prefetch frontier");
    reject_work([](auto& w) { w.rows[1].states[1].source = w.rows[0].states[1].destination; },
                "accepted a cross-row read after write");
    reject_work([](auto& w) { w.rows[1].states[1].destination = w.rows[0].states[1].source; },
                "accepted a cross-row write after read");
    reject_work([](auto& w) { w.rows[1].states[1].destination = w.rows[0].states[1].destination; },
                "accepted a cross-row double write");
    input.rows[0].member = 1;
    rejects<std::invalid_argument>([&] { spec.validate(work, request, input); },
                                   "accepted a mask for an unsampled member");
    auto bad_commit             = commit;
    bad_commit.rows[1].accepted = 3;
    rejects<std::invalid_argument>([&] { spec.validate(work, result, bad_commit); },
                                   "accepted a partial unsampled row");
    result.rows[1].tokens = {13};
    rejects<std::invalid_argument>([&] { spec.validate(work, result, commit); },
                                   "accepted generated output on an unsampled row");
    auto hits       = work;
    auto& operation = std::get<q4::ForwardWork>(hits.operation);
    operation.prefetch.reset();
    for (auto& row : operation.rows) {
        row.ids.clear();
        row.rope_positions.clear();
        row.states        = {{0, {0, 0}}, {1, {0, 0}}};
        row.main_frontier = 9;
        row.sample        = true;
    }
    spec.validate(hits, rt::FrameKind::Compute);

    // The first draft would have been consumed only if the host kept both licensed
    // outputs. A stop after the first token must not fault on that rejected suffix.
    q4::SpeculativeWork verify;
    verify.rows = {forward.rows.front()};
    verify.draft_extents = {1};
    const q4::Work round{{}, verify};
    q4::RowResult output{.drafts = 1, .accepted_drafts = 1, .tokens = {11,12},
                         .draft_confidences = {1.f}};
    output.read_draft_flags(std::array<std::int32_t,2>{0,1});
    q4::Commit accept{{{verify.rows[0].member, verify.rows[0].states, 1, true}}};
    spec.validate_commit(round, {&output, 1}, accept);
    accept.rows[0].accepted = 2;
    rejects<std::invalid_argument>([&] { spec.validate_commit(round, {&output, 1}, accept); },
                                   "adopted a non-finite speculative cache column");
}

// Drive the production Session through result, commit and retirement without device weights.
class Executor final : public rt::Executor<q4::ExecutionTypes> {
public:
    explicit Executor(q4::WorkContract contract, std::optional<q4::SampleKind> fault = {},
                      bool draft_overflow = false)
        : rt::Executor<q4::ExecutionTypes>(contract.shape.max_concurrency),
          contract_(std::move(contract)), fault_(fault), draft_overflow_(draft_overflow) {}

    void bind_to_current_thread() override {}

    rt::SessionEpoch epoch() const noexcept override { return {1}; }

    rt::ExecutionCapacity capacity() const noexcept override { return {1, 1}; }

    std::optional<rt::ExecutionReservation> try_reserve(rt::FrameKind kind) override {
        return frames_.try_reserve(kind);
    }

    rt::ExecutionTicket submit(rt::ExecutionReservation reservation, q4::Work work) override {
        contract_.validate(work, reservation.frame().kind);
        const rt::ExecutionTicket ticket{epoch(), ++command_,
                                         frames_.accept(std::move(reservation))};
        if (const auto* context = std::get_if<q4::ContextWork>(&work.operation)) {
            events_.emplace_back(rt::ResultReady<q4::ExecutionTypes>{ticket, q4::ContextResult{}});
            if (fault_ && !context->bindings.empty() && ++bindings_ == 2)
                held_binding_ = ticket;
            else
                retire(ticket);
        } else {
            work_ = std::move(work);
            result_.rows.clear();
            const auto& forward = std::get<q4::ForwardWork>(work_.operation);
            for (const auto& row : q4::work_rows(work_)) {
                auto& output     = result_.rows.emplace_back();
                output.processed = row.ids.size();
                auto& anchor = prompt_anchors_[row.member.residency.lane.value];
                if (forward.kind == q4::ForwardKind::Prefill && !row.ids.empty())
                    anchor = row.ids.front();
                if (forward.kind == q4::ForwardKind::Prefill && fault_ == q4::SampleKind::None &&
                    row.check_prefill_state(draft_overflow_) && !injected_) {
                    // The hidden column and K are finite. Use the actual stored V
                    // (BF16-representable dot, rounded to FP16 by the materializer).
                    if (draft_overflow_) {
                        const float projected = (anchor == 'A' ? 2.0f : 1.0f) * 32768.0f;
                        const __half_raw value = __float2half_rn(projected);
                        const std::uint16_t key = 0x3f80;
                        output.nonfinite_state =
                            ops::common::DraftKVHead{&key, &value.x}.nonfinite(0);
                    } else
                        output.nonfinite_state = anchor == 'A';
                    injected_ = output.nonfinite_state;
                }
                if (row.sample || forward.sample == q4::SampleKind::NextToken) {
                    TokenId id = static_cast<TokenId>(10 + result_.rows.size());
                    if (fault_) {
                        // Keep the prompt's anchor ID through prefill so decode faults follow
                        // the request, including when a capture leaves a zero-token sample.
                        id = forward.sample == q4::SampleKind::FirstToken ? anchor
                                                                         : row.ids.front();
                        if (!draft_overflow_ && !injected_ && fault_ == forward.sample &&
                            (id == 'A' || contract_.shape.draft_tokens)) {
                            injected_ = true;
                            id = fault_ == q4::SampleKind::FirstToken
                                     ? -1
                                     : static_cast<TokenId>(contract_.public_tokens);
                        }
                    }
                    output.tokens = {id};
                    if (forward.sample == q4::SampleKind::NextToken && contract_.shape.draft_tokens) {
                        output.tokens = {anchor};
                        output.target_top1_probability = injected_ ? -1.0f : 1.0f;
                        if (draft_overflow_) {
                            // Finite target decision; the independent draft context dot
                            // overflows only when its BF16 result is stored as FP16 V.
                            const __half_raw value = ops::detail::context_kv::stored_value(
                                (row.ids.front() == 'A' ? 2.f : 1.f) * 32768.f);
                            const std::uint16_t key = 0x3f80;
                            const std::int32_t flag = ops::common::DraftKVHead{&key, &value.x}.nonfinite(0);
                            output.read_draft_flags({&flag, 1});
                        }
                    }
                }
            }
            events_.emplace_back(rt::ResultReady<q4::ExecutionTypes>{
                ticket, result_, {q4::ExecutionTypes::describe_work(work_), {}, {}}});
        }
        return ticket;
    }

    void supply(rt::ExecutionTicket, rt::DecisionInput) override {
        throw std::logic_error("unexpected decision in the Session fixture");
    }

    rt::CommitReceipt commit(rt::ExecutionTicket ticket, q4::Commit value) override {
        contract_.validate_commit(work_, result_.rows, value);
        if (std::ranges::any_of(value.rows, &q4::CommitRow::failed)) {
            saw_failed_commit = true;
            const auto good = std::ranges::count_if(
                value.rows, [](const auto& row) { return !row.failed && row.accepted != 0; });
            const auto bad = std::ranges::count_if(value.rows, [](const auto& row) {
                return row.failed && row.terminal && row.accepted == 0;
            });
            isolated_commit = value.rows.size() == 2 && good == 1 && bad == 1;
        }
        committed = std::move(value.rows);
        retire(ticket);
        return {ticket, {command_}};
    }

    void discard(rt::ExecutionTicket ticket) override { retire(ticket); }

    std::optional<rt::ExecutionEvent<q4::ExecutionTypes>> poll() override {
        if (hold_poll || events_.empty()) return {};
        auto event = std::move(events_.front());
        events_.pop_front();
        if (auto* retired = std::get_if<rt::DeviceRetired>(&event))
            frames_.retire(retired->ticket.frame);
        return event;
    }

    void flush() override {
        if (held_binding_ && --binding_flushes_ == 0) {
            retire(*held_binding_);
            held_binding_.reset();
        }
    }

    void drain() override {
        events_.clear();
        frames_.retire_submitted();
    }

    void fail(std::string) override { failed_ = true; }

    bool failed() const noexcept override { return failed_; }

    bool has_pending_work() const noexcept override { return frames_.in_flight(); }

    void measure(rt::MeasurementCommand) override {}

    void observe_in_flight(std::vector<ExecutionProgress>&) const override {}

    std::vector<q4::CommitRow> committed;
    std::atomic<bool> hold_poll{false}, isolated_commit{false}, saw_failed_commit{false};

private:
    void retire(rt::ExecutionTicket ticket) {
        events_.emplace_back(rt::DeviceRetired{ticket, {++command_}, {}});
    }

    q4::WorkContract contract_;
    q4::Work work_;
    q4::ComputeResult result_;
    rt::ExecutionPool frames_{{1, 1}};
    std::deque<rt::ExecutionEvent<q4::ExecutionTypes>> events_;
    std::uint64_t command_ = 0;
    bool failed_           = false;
    std::optional<q4::SampleKind> fault_;
    bool draft_overflow_ = false;
    bool injected_ = false;
    unsigned bindings_ = 0, binding_flushes_ = 8;
    std::optional<rt::ExecutionTicket> held_binding_;
    std::array<TokenId, batch> prompt_anchors_{};
};

template <class Event>
Event next(q4::Session& session) {
    for (int i = 0; i < 32; ++i)
        if (auto event = session.poll())
            if (auto* result = std::get_if<Event>(&event->result)) return std::move(*result);
    throw std::runtime_error("prefill Session event did not arrive");
}

q4::SessionPlan packed_plan(const q4::WorkContract& spec) {
    q4::SessionPlan plan{spec.shape, spec.batches};
    plan.context = {.ranks                 = {{0, 1 << 20, 0}},
                    .state                 = {32, {{0, {{0, 256, 256}}}}},
                    .pools                 = {{.pool_id       = 0,
                                               .logical_pages = 64,
                                               .histories     = 32,
                                               .page_capacity = 2,
                                               .table_rows    = batch,
                                               .parts         = {{0, {512, 256}}}}},
                    .metadata_budget_bytes = 4 << 20};
    return plan;
}

void mixed_session(const std::shared_ptr<const q4::ModelDefinition>& definition) {
    const auto spec = contract();
    Executor executor(spec);
    q4::Session session(q4::prepare_session(definition, packed_plan(spec)), executor);
    const auto bind = [&](std::uint32_t lane, std::uint32_t count, bool capture = false) {
        models::qwen::PreparedPromptData prompt;
        prompt.token_ids.assign(count, static_cast<TokenId>(lane));
        prompt.token_types.resize(count);
        prompt.positions.resize(3 * count);
        for (std::uint32_t axis = 0; axis < 3; ++axis)
            std::iota(prompt.positions.begin() + axis * count,
                      prompt.positions.begin() + (axis + 1) * count, 0);
        auto base =
            session.plan_request(models::qwen::FrontendTestAccess::from_data(std::move(prompt)),
                                 {.requested_output_tokens = 4, .allow_prefix_reuse = capture});
        const auto source = session.inspect_source(base, {});
        require(source && session.start_binding(base, {lane}, *source, nullptr,
                                                q4::ExecutionUnitKind::Prefill, count),
                "could not reserve a prefill binding");
        auto progress = next<q4::ContextProgress>(session);
        require(progress.published && progress.sequence, "prefill binding was not published");
        return *progress.sequence;
    };
    const std::array members{bind(0, 2), bind(1, 9), bind(2, 6, true), bind(3, 8)};
    const q4::ExecutionUnit boundary{members[2], q4::ExecutionUnitKind::Prefill, 6};
    require(bool(session.reserve_units({&boundary, 1})),
            "could not reserve the checkpoint-boundary prefill");
    const auto capture = session.prepare_capture(members[2]);
    require(capture && capture->reserved, "could not prepare the input capture");
    require(session.start_prefill(members[2]).has_value(), "could not start the boundary prefill");
    auto initial = next<q4::PrefillProgress>(session);
    require(initial.rows[0].capture_ready && !initial.pending,
            "checkpoint boundary sampled before its capture");
    session.skip_capture(members[2]);
    require(session.prefill_candidate(members[2]).zero_token_sample, "expected a zero-token hit");

    const std::array grants{rt::PrefillGrant{2}, rt::PrefillGrant{3}, rt::PrefillGrant{0},
                            rt::PrefillGrant{4}};
    std::array<q4::ExecutionUnit, batch> units;
    for (std::size_t b = 0; b < batch; ++b)
        units[b] = {members[b], q4::ExecutionUnitKind::Prefill, grants[b].max_tokens};
    require(session.prefill_budget_policy().max_sequences_per_step == batch &&
                session.reserve_units(units) && session.start_prefill(members, grants),
            "mixed prefill could not start all members");
    auto progress = next<q4::PrefillProgress>(session);
    require(progress.pending && progress.rows.size() == batch, "mixed prefill omitted its result");
    auto& pending = *progress.pending;
    require(pending.row_stride() == 1 &&
                std::ranges::equal(pending.row_counts(), std::array{1, 0, 1, 0}) &&
                std::ranges::equal(pending.tokens(), std::array<TokenId, batch>{11, 0, 13, 0}),
            "mixed prefill changed sampled membership");
    for (std::size_t b = 0; b < batch; ++b)
        require(progress.rows[b].processed_prompt_tokens == grants[b].max_tokens &&
                    progress.rows[b].complete == pending.row_sampled(b),
                "mixed prefill changed a row extent");
    const std::array decisions{rt::CommitDecision{.accepted_tokens = 1}, rt::CommitDecision{},
                               rt::CommitDecision{.accepted_tokens = 1, .terminal = true},
                               rt::CommitDecision{.terminal = true, .cancelled = true}};
    const auto committed = session.commit(std::move(pending), decisions);
    require(committed.rows[0].disposition == rt::CommitDisposition::Active &&
                committed.rows[1].disposition == rt::CommitDisposition::Active &&
                committed.rows[2].disposition == rt::CommitDisposition::Finishable &&
                committed.rows[3].disposition == rt::CommitDisposition::CancelledReleased &&
                executor.committed[0].accepted == 1 && executor.committed[1].accepted == 3 &&
                executor.committed[2].accepted == 1 && executor.committed[3].accepted == 0,
            "mixed commit confused generated, processed and cancelled tokens");
    (void)next<rt::ExecutionComplete>(session);
    require(session.prefill_candidate(members[1]).remaining_tokens == 6 &&
                session.decode_frontier(members[0]) == 2 &&
                session.finish(members[2]).status == rt::ConsumeStatus::Consumed &&
                session.abort(members[3]).status == rt::ConsumeStatus::InvariantMismatch,
            "mixed commit lost a frontier or left a cancelled request resident");
}

void engine_numerical_failure(const std::shared_ptr<const q4::ModelDefinition>& definition,
                              q4::SampleKind fault, bool calibration = false,
                              bool draft_overflow = false, bool pin_fallback = false) {
    auto spec = contract();
    const bool terminal_cache = fault == q4::SampleKind::NextToken && draft_overflow;
    if (terminal_cache) {
        spec.shape.speculative = SpeculativeBackend::DFlash2;
        spec.shape.draft_tokens = 1;
        spec.shape.length_policy = SpeculativeLengthPolicy::Fixed;
    }
    if (calibration) {
        spec.shape.max_concurrency = 1;
        spec.shape.speculative = SpeculativeBackend::DFlash2;
        spec.shape.draft_tokens = 1;
        spec.batches = std::make_shared<const models::BatchExecutionPlan>(
            models::make_batch_execution_spec(1, 1, false));
    }
    Executor executor(spec, fault, draft_overflow);
    executor.hold_poll = !calibration;
    q4::Session session(q4::prepare_session(definition, packed_plan(spec)), executor);
    EngineOptions options;
    options.max_context           = spec.shape.max_context;
    options.max_concurrency       = spec.shape.max_concurrency;
    options.enable_vision         = false;
    options.context_cache.enabled = true;
    options.speculative.backend = spec.shape.speculative;
    options.speculative.draft_tokens = spec.shape.draft_tokens;
    options.speculative.length_policy = spec.shape.length_policy;
    auto frontend = q4::create_frontend(*definition, options);
    struct Instance {
        using ModelContract = q4::RuntimeTypes;
        models::qwen::Frontend& frontend;
        Executor* executor;
        q4::Session* session;
    } instance{frontend, &executor, &session};
    unsigned calibration_starts = 0;
    std::optional<price_profile::Refusal> price_refusal;
    if (pin_fallback) {
        options.speculative_cost_table = {"prices.json", std::string(64, 'a')};
        options.startup_observer.callback = [&](const StartupEvent& event) {
            if (event.phase == StartupPhase::SpeculativeCalibration &&
                event.status == StartupStatus::Begin)
                ++calibration_starts;
        };
        price_refusal.emplace(SpeculativeCostTableRefusal::UnattestedRank);
        bool strict_failed = false;
        try {
            rt::EngineCore<Instance> strict(instance, options, {}, {}, {}, price_refusal);
        } catch (const price_profile::Refusal& failure) {
            strict_failed = failure.reason() == SpeculativeCostTableRefusal::UnattestedRank;
        }
        require(strict_failed && calibration_starts == 0,
                "strict early pin refusal admitted requests or attempted calibration");
        options.speculative_cost_table.on_refusal = SpeculativeCostTablePolicy::Adaptive;
    }
    rt::EngineCore<Instance> engine(instance, options, {}, {}, {}, price_refusal);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const CancellationView timeout([&] { return std::chrono::steady_clock::now() >= deadline; });
    const auto submit = [&](TokenId id, std::uint32_t budget, std::string digest = {}, int length = 3) {
        auto prompt = frontend.prepare_tokens(std::vector<TokenId>(length, id));
        if (fault == q4::SampleKind::None || terminal_cache) {
            auto data = models::qwen::PreparedPromptAccess::take(std::move(prompt));
            data.context_cache.opportunities.push_back({.evidence = SharedCandidateEvidence::ExplicitBoundary,
                                                        .frontier = 3});
            prompt = models::qwen::FrontendTestAccess::from_data(std::move(data));
        }
        const auto summary = prompt.summary();
        rt::ResolvedRequestOptions request;
        request.execution.requested_output_tokens = budget;
        request.output.raw = true;
        request.stop.include_model_defaults = false;
        return engine.submit(std::move(prompt), summary, 0, request, OutputConsumerMode::Aggregate,
                             {}, deadline, std::move(digest), "endpoint");
    };
    if (calibration) {
        const auto startup = engine.take_speculative_startup();
        if (pin_fallback)
            require(startup && startup->state == SpeculativeCostTableState::Degraded &&
                        startup->refusal_reason == SpeculativeCostTableRefusal::UnattestedRank &&
                        startup->loaded_sha256.empty() && !startup->costs_pinned &&
                        calibration_starts == 1,
                    "a rank refusal did not enter the real adaptive calibration path once");
        require(executor.saw_failed_commit && startup && !startup->calibrated &&
                    startup->calibration_anchors == 0 && engine.is_available() &&
                    submit('B', 1).wait(nullptr, timeout).generated_token_ids == std::vector<TokenId>{'B'},
                "failed startup probe became a timing anchor or prevented serving");
        return;
    }
    const std::string bad_session(64, 'a'), good_session(64, 'b');
    const auto budget = fault == q4::SampleKind::NextToken ? 2U : 1U;
    auto bad = submit('A', budget, bad_session);
    auto good = submit('B', budget, good_session);
    executor.hold_poll = false;
    bool numerical = false;
    try {
        (void)bad.wait(nullptr, timeout);
    } catch (const RequestError& error) {
        numerical = error.kind() == RequestErrorKind::NumericalFailure;
    }
    const auto healthy = good.wait(nullptr, timeout);
    const auto stats = engine.snapshot().runtime;
    require(numerical && executor.isolated_commit && engine.is_available() &&
                healthy.finish_reason == FinishReason::OutputLimit &&
                healthy.generated_token_ids == std::vector<TokenId>(budget, 'B'),
            "numerical failure did not retire only one member of the Engine batch");
    require(stats.requests.failed == 1 && stats.prefix_cache.continuation.published == 1,
            "failed generation published a continuation or healthy generation lost its own");
    if (fault == q4::SampleKind::None)
        require(stats.prefix_cache.shared_prefix.published == 1,
                "failed frontier was shared or healthy frontier was not published");
    require(engine.checkpoint_call(rt::EngineCore<Instance>::CheckpointCall::Prepare, [&] {
        const auto points = session.recovery_points();
        const auto target = [&](TokenId id) {
            return session.plan_request(frontend.prepare_tokens(std::vector<TokenId>(6, id)),
                                        {.requested_output_tokens = 1});
        };
        const auto failed_target = target('A'), healthy_target = target('B');
        const auto matches_point = [&](const auto& base) {
            return std::ranges::any_of(points, [&](const auto& point) {
                return (fault == q4::SampleKind::None ||
                        session.checkpoint_metadata(point.handle).role == rt::CheckpointRole::Continuation) &&
                       session.checkpoint_matches(point.handle, base);
            });
        };
        require(!matches_point(failed_target) && matches_point(healthy_target),
                "native checkpoint catalog retained the failed continuation");
    }), "could not inspect the checkpoint catalog after row retirement");
    const auto retry = submit('A', 1, bad_session, terminal_cache ? 4 : 3).wait(nullptr, timeout);
    require(retry.generated_token_ids == std::vector<TokenId>{'A'} &&
                (!terminal_cache || retry.stats.reused_prompt_tokens == 3) &&
                (fault != q4::SampleKind::None || !retry.stats.reused_prompt_tokens),
            "the next request on the failed session could not generate");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 4) {
            auto spec = contract();
            spec.shape.max_context = spec.shape.prefill_chunk = 384;
            spec.shape.max_concurrency = 2;
            spec.batches = std::make_shared<const models::BatchExecutionPlan>(
                models::make_batch_execution_spec(2, 1, false));
            Executor executor(spec);
            durable_admission(argv[2], argv[3], q4::read_definition(artifact::Reader(argv[1])),
                              spec, executor);
            return 0;
        }
        if (argc == 3) {
            const auto definition = q4::read_definition(artifact::Reader(argv[1]));
            const std::string_view name(argv[2]);
            if (name == "capture" || name == "draft-capture")
                engine_numerical_failure(definition, q4::SampleKind::None, false, name == "draft-capture");
            else if (name == "draft-terminal")
                engine_numerical_failure(definition, q4::SampleKind::NextToken, false, true);
            else if (name == "calibration-prefill" || name == "calibration-decode")
                engine_numerical_failure(definition, name == "calibration-prefill" ? q4::SampleKind::FirstToken
                                                                                   : q4::SampleKind::NextToken, true);
            else if (name == "pin-fallback")
                engine_numerical_failure(definition, q4::SampleKind::FirstToken, true, false, true);
            else
                throw std::invalid_argument("unknown containment case");
            return 0;
        }
        require(argc == 2, "expected a synthetic definition path");
        work_contract();
        const artifact::Reader reader(argv[1]);
        const auto definition = q4::read_definition(reader);
        mixed_session(definition);
        engine_numerical_failure(definition, q4::SampleKind::FirstToken);
        engine_numerical_failure(definition, q4::SampleKind::NextToken);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
