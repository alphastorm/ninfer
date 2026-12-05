#include "rank_fixture.h"
#include "test_durable_files.h"
#include "models/common/qwen/frontend/test_access.h"
#include "models/qwen4/session/durable_layout.h"
#include "runtime/engine/rank_price_profile.h"
#include "runtime/engine/speculative_calibration.h"
#include "runtime/executor/local_executor.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <unistd.h>

namespace {
using namespace ninfer;
using namespace ninfer::test::durable;
namespace q4 = models::qwen4;
namespace qwen = models::qwen;
namespace ctx = models::context;
using Clock = std::chrono::steady_clock;
constexpr std::uint32_t dflash2_window = 7;

void pump(q4::Session& s, auto&& pending) {
    const auto deadline = Clock::now() + std::chrono::minutes(3);
    while (pending()) {
        if (!s.poll()) std::this_thread::yield();
        require(Clock::now() < deadline, "rank did not retire");
    }
}
template<class T> T next(q4::Session& s) {
    const auto deadline = Clock::now() + std::chrono::minutes(3);
    do {
        if (auto e = s.poll()) {
            if (auto* result = std::get_if<T>(&e->result)) return std::move(*result);
            require(std::holds_alternative<runtime::ExecutionComplete>(e->result),
                    "unexpected rank event");
        } else std::this_thread::yield();
    } while (Clock::now() < deadline);
    throw std::runtime_error("rank result timed out");
}

struct Generation {
    std::vector<q4::CheckpointHandle> points;
    std::vector<TokenId> tokens;
    std::uint32_t reused;
};

Generation generate(q4::Session& s, qwen::PreparedPrompt prompt,
                    std::optional<q4::CheckpointHandle> from, std::uint32_t target,
                    bool capture, bool partial) {
    auto base = s.plan_request(std::move(prompt),
                               {.sampling = {.temperature = 0, .top_k = 1},
                                .requested_output_tokens = target});
    const auto source = s.inspect_source(base, from);
    require(source && !source->consume_source && s.start_binding(base, {0}, *source, nullptr,
                q4::ExecutionUnitKind::Prefill, base.summary().prompt_tokens), "root/fork refused");
    auto bound = next<q4::ContextProgress>(s);
    require(bound.published && bound.sequence, "binding did not publish");
    const auto seq = *bound.sequence;
    Generation g{.reused = source->reused_tokens};
    const auto reserve = [&](auto kind, auto tokens) {
        const q4::ExecutionUnit unit{seq, kind, tokens};
        require(bool(s.reserve_units({&unit, 1})), "unit reservation failed");
    };
    bool cut = false;
    auto accept = [&](q4::PendingBatch&& batch, bool decode) {
        auto n = static_cast<unsigned>(batch.row_counts()[0]);
        require(n > 0 && n <= target - g.tokens.size(), "invalid greedy row count");
        if (decode && partial && n > 1) { --n; cut = true; }
        g.tokens.insert(g.tokens.end(), batch.tokens().begin(), batch.tokens().begin() + n);
        const runtime::CommitDecision decision{n, cut || g.tokens.size() == target};
        (void)s.commit(std::move(batch), {&decision, 1});
        pump(s, [&] { return s.execution_pending(seq); });
    };
    while (g.tokens.empty()) {
        reserve(q4::ExecutionUnitKind::Prefill, s.prefill_candidate(seq).unit_max_tokens);
        if (capture) {
            const auto prep = s.prepare_capture(seq, {}, runtime::CaptureStorage::Device);
            require(!prep || prep->reserved, "capture capacity unavailable");
        }
        require(s.start_prefill(seq).has_value(), "prefill submission failed");
        auto progress = next<q4::PrefillProgress>(s);
        // A sampled prefill reports the prospective boundary before its commit. Capture
        // only after the accepted row and all its physical writes have retired.
        if (progress.pending) accept(std::move(*progress.pending), false);
        if (progress.rows.at(0).capture_ready) {
            require(s.start_capture(seq) == runtime::ContextStart::Started, "capture refused");
            auto result = next<q4::ContextProgress>(s);
            require(result.published && !result.captured_checkpoints.empty(), "missing capture");
            for (auto h : result.captured_checkpoints) {
                if (s.checkpoint_metadata(h).role != runtime::CheckpointRole::SharedPrefix)
                    g.points.push_back(h);
                else require(s.release_checkpoint(h), "shared capture leaked");
            }
        }
    }
    while (!cut && g.tokens.size() < target) {
        const runtime::RoundBudget budget{target - static_cast<unsigned>(g.tokens.size())};
        reserve(q4::ExecutionUnitKind::Decode, budget.generated_tokens_remaining);
        // The wrap fixture needs an actual draft to cut, regardless of whether the
        // pinned adaptive table would select ordinary decode at that frontier.
        const auto drafts = std::min(dflash2_window, budget.generated_tokens_remaining - 1);
        const auto submitted = partial ? s.start_decode_extents({&seq, 1}, {&drafts, 1})
                                       : s.start_decode({&seq, 1}, {&budget, 1});
        require(submitted.has_value(), "decode submission failed");
        accept(next<q4::PendingBatch>(s), true);
    }
    require(!partial || cut, "workload did not partially accept a draft");
    auto finish = s.finish(seq);
    require(finish.checkpoint.has_value(), "endpoint not retained");
    g.points.push_back(*finish.checkpoint);
    pump(s, [&] { return s.has_context_operation(); });
    return g;
}

qwen::PreparedPrompt seed(qwen::Frontend& frontend, std::string_view name,
                          const fs::path& root, unsigned ring) {
    if (name == "text" || name == "one" || name == "wrap") {
        // Crossing a page boundary while keeping a partial compression group.
        std::vector<TokenId> ids(name == "one" ? 1 : name == "wrap" ? ring + 65 : 65);
        for (std::size_t i = 0; i < ids.size(); ++i) ids[i] = 90 + (i % 13);
        return frontend.prepare_tokens(std::move(ids));
    }
    PromptInput in;
    in.options.enable_thinking = false;
    in.messages = {{.role = ChatRole::System, .parts = {{.text = "Answer briefly."}}},
                   {.role = ChatRole::User, .parts = {{.text = "Describe the result."}}}};
    in.context_cache.allow_engine_automatic_shared_prefixes = false;
    in.context_cache.markers.push_back({.after_message_count = 1,
                                       .kind = PromptCacheMarkerKind::PrivateLongAnchor,
                                       .location = PromptCacheMarkerLocation::MessageBoundary});
    if (name == "tool") {
        in.options.tool_jsons = {R"({"type":"function","function":{"name":"lookup","parameters":{"type":"object"}}})"};
        in.messages.push_back({.role = ChatRole::Assistant, .tool_calls = {{"a", "lookup", "{}"}}});
        in.messages.push_back({.role = ChatRole::Tool, .parts = {{.text = "seven"}}, .tool_call_id = "a"});
    } else {
        std::ifstream image(root / "image.png", std::ios::binary);
        OwnedMedia media{.kind = MediaKind::Image,
                         .bytes = {std::istreambuf_iterator<char>(image), {}},
                         .media_type = "image/png"};
        in.messages.back().parts.push_back({.kind = MessagePartKind::Media, .media = std::move(media)});
    }
    return frontend.prepare(std::move(in));
}

qwen::PreparedPrompt follow(qwen::PreparedPrompt original, const runtime::DurableIdentity& id) {
    auto data = qwen::PreparedPromptAccess::take(std::move(original));
    const auto n = data.token_ids.size();
    const auto f = id.ledger.size();
    require(std::equal(id.ledger.begin(), id.ledger.begin() + std::min(n, f),
                       data.token_ids.begin()), "gate prompt no longer matches consumed identity");
    if (f > n) data.token_ids.insert(data.token_ids.end(), id.ledger.begin() + n, id.ledger.end());
    data.token_ids.push_back(198);
    const auto next_n = data.token_ids.size();
    data.token_types.resize(next_n);
    auto previous = std::move(data.positions);
    data.positions.resize(3 * next_n);
    for (unsigned axis = 0; axis < 3; ++axis) {
        auto dest = data.positions.begin() + axis * next_n;
        std::copy_n(previous.begin() + axis * n, n, dest);
        for (auto t = n; t < next_n; ++t) dest[t] = static_cast<int>(t) + data.rope_delta;
    }
    return qwen::FrontendTestAccess::from_data(std::move(data));
}

void clean(q4::Session& s, const std::vector<q4::CheckpointHandle>& handles) {
    for (auto h : handles) require(s.release_checkpoint(h), "checkpoint still borrowed");
}
void empty(q4::Session& s) {
    const auto used = s.physical_usage();
    require(!used.state_objects && std::ranges::all_of(used.kv_page_groups,
                                                       [](auto count) { return !count; }) &&
            std::ranges::all_of(used.pools, [](const auto& p) {
                return !p.live_bytes && !p.reserved_bytes && !p.pending_retirement_bytes;
            }), "native records or provisional destinations leaked");
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 4, "expected stage, output directory and backend");
    const auto* path = std::getenv("NINFER_QWEN4_TEST_ARTIFACT");
    if (!path) return 77;
    std::string mode(argv[1]), backend(argv[3]);
    const bool exporting = mode == "export";
    const bool importing = mode == "import";
    const bool pin_prices = backend == "dflash2" && (exporting || importing);
    const fs::path root(argv[2]);
    auto device = std::make_unique<DeviceContext>();
    EngineOptions o;
    o.use_cuda_graph = false;
    o.enable_vision = true;
    o.max_concurrency = 1;
    o.max_context = 8192;
    o.prefill_chunk = 128;
    o.context_capacity = ContextCapacityPolicy::explicit_capacity(2ULL << 30);
    o.context_cache.host_capacity_bytes = 2ULL << 30;
    o.linear_state_dtype = mode == "different-dtype" ? LinearStateDType::BFloat16 : LinearStateDType::Float32;
    const auto selected_backend = mode == "different-backend" ? (backend == "none" ? "mtp" : "none") : backend;
    o.speculative = {selected_backend == "none" ? SpeculativeBackend::None :
                     selected_backend == "mtp" ? SpeculativeBackend::Mtp : SpeculativeBackend::DFlash2,
                     selected_backend == "none" ? 0U : selected_backend == "mtp" ? 1U : dflash2_window,
                     // Fixed MTP with an explicit budget never consults the timing model.
                     ProposalHead::Full, backend == "dflash2" ? SpeculativeLengthPolicy::Adaptive
                                                               : SpeculativeLengthPolicy::Fixed};
    artifact::Reader reader(path);
    q4::Startup startup(reader, reader, o, device->device());
    auto selected = test::flash_next::plan_rank(startup, *device, o);
    auto control = q4::plan_session(selected.sequence);
    auto model = startup.materialize(*device, selected, {});
    LoadSummary load_summary;
    if (pin_prices) {
        const auto table = root / "speculative-cost.json";
        (exporting ? o.save_speculative_cost_table : o.speculative_cost_table) = table;
        startup.describe_load(load_summary, *model);
        load_summary.prefill_signature = startup.prefill_signature(selected.preparation, selected.chunk);
        load_summary.price_rank_profiles.push_back(runtime::rank_price_profile(*device, selected));
    }
    auto instance = std::make_unique<runtime::RankModelInstance<q4::RuntimeTypes>>(
        std::move(model), startup.profile);
    instance->program = std::make_unique<q4::RankProgram>(instance->parameters,
                                                          std::move(selected.sequence), *device);
    q4::bind_durable_rank(control, *instance->program);
    auto worker = std::make_unique<runtime::RankWorker<q4::RuntimeTypes>>(std::move(device),
                                                                         std::move(instance));
    runtime::LocalExecutor<q4::RuntimeTypes> executor(std::move(worker), {1}, 1);
    q4::Session s(q4::prepare_session(startup.definition(), std::move(control)), executor);
    auto frontend = startup.frontend(o);
    if (pin_prices) {
        const auto constraints = s.calibration_constraints();
        if (exporting) {
            struct CalibrationInput {
                using ModelContract = q4::RuntimeTypes;
                qwen::Frontend& frontend;
                runtime::LocalExecutor<q4::RuntimeTypes>* executor;
                q4::Session* session;
            } calibration{frontend, &executor, &s};
            executor.bind_to_current_thread();
            require(runtime::calibrate_speculative(calibration, {}, constraints).has_value(),
                    "DFlash2 cost calibration did not measure a fit");
            empty(s);
        }
        const EngineDescription execution{.ranks = {executor.rank_descriptions().front()}};
        s.startup_cost_model().pin_startup_table(o, execution, load_summary,
            startup.definition()->artifact_id(), s.decode_target_widths(), constraints);
    }
    const auto* layout = s.checkpoint_layout();
    require(layout, "missing local rank binding");
    const auto ring = layout->draft_ring.empty() ? 0 : layout->draft_ring[0].capacity;
    runtime::DurableLimits limits;
    std::vector<std::string> cases{"text", "image", "tool"};
    if (backend == "mtp") cases.push_back("one");
    if (backend == "dflash2") cases.push_back("wrap");
    for (const auto& name : cases) {
        const auto dir = root / name;
        std::vector<q4::CheckpointHandle> points;
        if (exporting) {
            auto original = seed(frontend, name, root, ring);
            if (name == "tool")
                require(qwen::PreparedPromptAccess::view(original).identity.rewrite_checkpoint.has_value(),
                        "tool input lacks a rewrite anchor");
            auto g = generate(s, std::move(original), {}, name == "one" ? 1 : name == "wrap" ? 64 : 8,
                              true, name == "wrap");
            points = std::move(g.points);
            Writer out(dir);
            {
                auto lease = s.prepare_checkpoint_export(points, limits, ctx::ContextMemory::Device);
                require(lease.write(out).points == points.size(), "export dropped private points");
            }
            require(!s.checkpoint_export_host_requirements(points).empty(), "expected missing Host replicas");
            require(s.start_checkpoint_export_host_copy(points) == runtime::ContextStart::Started,
                    "Host checkpoint copy not admitted");
            const auto deadline = Clock::now() + std::chrono::minutes(3);
            while (s.has_context_operation()) {
                (void)s.poll(false);
                require(Clock::now() < deadline, "held gate prevented accepted copy retirement");
            }
            require(s.checkpoint_export_host_requirements(points).empty(), "copy omitted required coverage");
            Writer promoted;
            auto host = s.prepare_checkpoint_export(points, limits, ctx::ContextMemory::Host);
            (void)host.write(promoted);
            require(promoted.inventory == out.inventory, "Host promotion changed native bytes");
        }
        Reader in(dir);
        auto set = ctx::durable::read_index(in, limits);
        const auto f = set.points.at(set.endpoint).main_frontier;
        if (mode.starts_with("different-")) {
            try { (void)s.prepare_checkpoint_import(std::move(set), limits); }
            catch (const ctx::durable::Error& e) {
                require(e.reason == runtime::DurableReason::FingerprintMismatch, "wrong refusal");
                empty(s); return 0;
            }
            throw std::runtime_error("incompatible loaded layout accepted");
        }
        if (name == "wrap") require(f > ring, "did not cross ring wrap");
        if (name == "one") require(f == 1 && set.points.at(set.endpoint).mtp_frontier == 0,
                                   "one-token MTP endpoint has wrong coverage");
        if (name == "image") require(!set.identities.at(set.points.at(set.endpoint).identity).vision_items.empty(),
                                     "image endpoint missing media identity");
        if (name == "tool")
            for (auto role : {runtime::DurablePointRole::InputReplay, runtime::DurablePointRole::LongAnchor})
                require(std::ranges::any_of(set.points, [role](auto& p) { return p.role == role; }),
                        "missing private tool rewrite/long anchor");
        if (name == "text") {
            // The captured 65-token input and later endpoint must share a logical KV prefix.
            const auto& h = set.histories.at(set.points.at(set.endpoint).histories[0].history);
            require(std::ranges::any_of(set.points, [&](auto& p) {
                const auto& earlier = set.histories.at(p.histories[0].history);
                return p.main_frontier == 65 && p.role == runtime::DurablePointRole::InputReplay &&
                       !earlier.pages.empty() && earlier.pages.front() == h.pages.front();
            }), "gate did not capture the shared page and partial QSA block");
        }
        Json reference;
        if (importing) {
            reference = load(dir / "reference.json");
            require(reference.at("pid") != ::getpid(), "restore reused export PID");
            s.validate_checkpoint_import(set, in, limits);
            empty(s);
            if (name == "text") {
                Reader cancel_reader(dir);
                auto cancelled = s.prepare_checkpoint_import(ctx::durable::read_index(cancel_reader, limits), limits);
                cancelled.fill(cancel_reader);
                (void)cancelled.stage();
                cancelled.cancel();
                require(!s.commit_import(cancelled), "cancelled import became visible");
                cancelled.abort();
                empty(s);
            }
            Reader restore(dir);
            auto op = s.prepare_checkpoint_import(ctx::durable::read_index(restore, limits), limits);
            op.fill(restore);
            std::vector<runtime::PrefixId> staged_prefixes;
            for (const auto& p : op.stage()) {
                require(p.prefix.owner && !s.valid_checkpoint(p.handle),
                        "staging did not retain an unpublished exact prefix");
                points.push_back(p.handle);
                staged_prefixes.push_back(p.prefix);
            }
            require(s.commit_import(op), "verified import did not commit");
            for (std::size_t i = 0; i < points.size(); ++i)
                require(s.checkpoint_prefix(points[i]) == staged_prefixes[i],
                        "published exact prefix differs from staged adoption");
            RoundTripWriter out(dir);
            auto lease = s.prepare_checkpoint_export(points, limits, ctx::ContextMemory::Host);
            (void)lease.write(out);
            out.require_equal();
            require(reference.at("samples").size() == points.size(), "continuation point count changed");
        }
        Json samples = Json::array();
        for (std::size_t i = 0; i < points.size(); ++i) {
            const auto& p = set.points.at(i);
            auto g = generate(s, follow(seed(frontend, name, root, ring), set.identities.at(p.identity)),
                              points[i], 5, false, false);
            require(g.reused == p.main_frontier, "continuation replayed instead of binding point");
            clean(s, g.points);
            std::string bytes;
            for (auto t : g.tokens)
                bytes += startup.definition()->resources().text.tokenizer->decode_token_bytes(t);
            Json sample = {g.reused, std::move(g.tokens),
                           crypto::sha256_hex(crypto::sha256(std::as_bytes(std::span(bytes))))};
            if (exporting) samples.push_back(std::move(sample));
            else if (sample != reference.at("samples").at(i))
                throw std::runtime_error(name + " point " + std::to_string(i) +
                                         ": restored next IDs or bytes differ from live");
        }
        if (exporting) save(dir / "reference.json", {{"pid", ::getpid()}, {"samples", std::move(samples)}});
        clean(s, points);
        empty(s);
    }
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
