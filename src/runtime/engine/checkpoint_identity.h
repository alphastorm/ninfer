#pragma once

#include "models/common/context/durable_codec.h"
#include "models/common/qwen/frontend/frontend.h"
#include "ninfer/observability/snapshot.h"
#include "product/speculative_options.h"

#include <algorithm>

namespace ninfer::runtime {

inline DurableFrontendIdentity checkpoint_frontend_identity(const models::qwen::LoadedFrontendIdentity& f) {
    return {f.template_sha256, f.tokenizer_sha256, f.resources_sha256, f.vision_preprocessing,
            std::string(f.parser_codec), std::string(f.identity_codec)};
}

inline DurableEngineIdentity checkpoint_engine_identity(const EngineOptions& o, const EngineDescription& description) {
    const auto& pools = description.context_pools;
    const auto device = std::ranges::find(pools, ContextMemoryDomain::Device, &ContextPoolCapacity::domain);
    if (device == pools.end() || device->rank != 0)
        throw models::context::durable::Error(DurableReason::UnsupportedCodec, "no local Device context pool");
    return {o.max_context, device->capacity_bytes, kv_cache_profile_info(o.kv_cache).name,
            linear_state_dtype_name(o.linear_state_dtype), o.max_concurrency, o.prefill_chunk,
            product::speculative_backend_name(o.speculative.backend), o.speculative.draft_tokens,
            product::speculative_length_policy_name(o.speculative.length_policy),
            o.speculative.proposal_head == ProposalHead::Optimized ? "optimized" : "full",
            o.enable_vision, o.use_cuda_graph, false};
}

} // namespace ninfer::runtime
