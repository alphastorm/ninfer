#pragma once

#include "models/common/context/durable_codec.h"
#include "models/qwen4/execution_shape.h"
#include "models/qwen4/state/continuation.h"

namespace ninfer::models::qwen4 {
struct PersistentLayout;

// Construct only for the selected local generation program. Component presence in the
// artifact alone says nothing about the active continuation.
[[nodiscard]] runtime::DurableNativeLayout durable_layout(const PersistentLayout&,
                                                          const ExecutionShape&);

struct DurableModelPolicy {
    std::uint32_t max_context, public_tokens;
    std::int32_t eos;
    bool ple, mtp;
    // Zero if vision is disabled.
    std::uint32_t vision_merge, vision_max_features;
};

void validate_durable_metadata(const runtime::DurablePoint&, const runtime::DurableIdentity&,
                               const DurableModelPolicy&);
[[nodiscard]] std::vector<context::durable::ByteRun>
durable_state_runs(const runtime::DurableNativeLayout&, const ContinuationMetadata&);

[[nodiscard]] constexpr std::uint32_t prefix_domain(const ExecutionShape& shape) {
    return (static_cast<std::uint32_t>(shape.kv_storage) << 16U) |
           (static_cast<std::uint32_t>(shape.linear_state_dtype) << 24U);
}
} // namespace ninfer::models::qwen4
