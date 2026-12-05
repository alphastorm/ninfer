#pragma once

#include "ninfer/engine.h"
#include "runtime/contract/durable_engine_api.h"
#include "../models/qwen4/test_durable_files.h"

#include <chrono>
#include <cstdlib>
#include <future>
#include <semaphore>

namespace ninfer::test::checkpoint {
using namespace runtime;
using namespace durable;
using namespace std::chrono_literals;
using Access = CheckpointEngineAccess;
inline const std::string digest(64, 'a');
inline constexpr std::string_view seed_tag = "seed";

inline EngineOptions options(std::uint64_t host_bytes) {
    EngineOptions options;
    const auto path = std::getenv("NINFER_TEST_QWEN4_DFLASH2_MODEL");
    require(path && *path, "NINFER_TEST_QWEN4_DFLASH2_MODEL is required");
    options.artifact_path = path;
    options.max_context = 8192;
    options.max_concurrency = 2;
    options.ple_placement = PlePlacement::Host;
    options.prefill_chunk = 128;
    options.context_cache.host_capacity_bytes = host_bytes;
    options.kv_cache = KvCacheStorage::Fp8E4m3fnGroup128Ue8m0;
    options.speculative = {SpeculativeBackend::DFlash2, 7, ProposalHead::Optimized,
                           SpeculativeLengthPolicy::Fixed};
    if (auto device = std::getenv("NINFER_TEST_QWEN4_DEVICE_BYTES"))
        options.context_capacity = ContextCapacityPolicy::explicit_capacity(std::stoull(device));
    return options;
}
inline RequestOptions generation(std::uint32_t tokens) {
    RequestOptions r;
    r.execution.requested_output_tokens = tokens;
    r.execution.allow_prefix_reuse = true;
    r.execution.sampling.temperature = 0;
    r.stop.include_model_defaults = false;
    r.output.raw = true;
    return r;
}
inline PromptInput named_input(std::string_view suffix = {}) {
    PromptInput input;
    input.options.enable_thinking = false;
    input.context_cache.reuse_scope = "http:" + digest;
    input.context_cache.session_key = input.context_cache.reuse_scope;
    input.context_cache.shared_reuse_scope = "principal:" + std::string(64, 'c');
    input.messages = {{.role = ChatRole::User, .parts = {{.text = "List three prime numbers."}}}};
    input.context_cache.markers.push_back({1, PromptCacheMarkerKind::PrivateLongAnchor});
    if (!suffix.empty()) {
        input.messages.push_back({.role = ChatRole::Assistant, .parts = {{.text = "2, 3, 5."}}});
        input.messages.push_back({.role = ChatRole::User, .parts = {{.text = std::string(suffix)}}});
    }
    return input;
}
inline PreparedPrompt named(Engine& engine, std::string_view suffix = {}) {
    return engine.prepare(named_input(suffix));
}
inline void seed(Engine& engine) {
    auto prompt = named(engine);
    Access::set_checkpoint_tag(prompt, seed_tag);
    auto h = engine.submit(std::move(prompt), generation(16));
    require(Access::publication_order(h) != 0, "missing publication order");
    require(h.wait().generated_token_ids.size() == 16, "seed failed to decode");
    Access::response_stored(engine, digest, seed_tag);
}
inline RuntimeFingerprintV2 identity(Engine& e) {
    return {.frontend = Access::frontend_identity(e), .native_layout = Access::checkpoint_layout(e),
            .engine = Access::engine_identity(e)};
}
} // namespace ninfer::test::checkpoint
