#pragma once

#include "core/price_profile.h"
#include "models/common/speculative/round_plan.h"
#include "ninfer/types.h"
#include "runtime/contract/resources.h"

namespace ninfer {
// Emitted by the rank that observed execution; a legacy worker emits only a SHA-256.
inline constexpr std::string_view rank_price_v4 = "v4:";

// Path/ordinal aliases are replaced by loaded artifact and physical rank identity.
// Chat templates and the observer affect input preparation / startup reporting, not
// the fixed calibration rounds. Everything else, including GPU timing, is kept.
inline auto price_exclusions(const EngineOptions& o) {
    // Import path, digest, and policy occupy the historical excluded input slot.
    return std::tie(o.artifact_path, o.chat_template_path, o.device,
                    o.speculative_cost_table, o.save_speculative_cost_table);
}
inline auto price_exclusions(const StartupObserver& o) { return std::tie(o.callback); }
inline auto price_exclusions(const RankDescriptor& r) { return std::tie(r.device); }
inline auto price_exclusions(const DeploymentRank& r) { return std::tie(r.device); }
inline auto price_exclusions(const DeploymentNode& n) { return std::tie(n.artifact); }
inline auto price_exclusions(const LoadSummary& l) {
    return std::tie(l.load_seconds, l.upload_seconds, l.artifact_bytes_read, l.host_to_device_bytes,
                    l.max_rank_staging_bytes, l.device_object_count, l.host_object_count);
}
inline bool needs_price_profile(const EngineOptions& o) {
    return !o.speculative_cost_table.path.empty() || !o.save_speculative_cost_table.empty();
}
} // namespace ninfer

namespace ninfer::runtime {
// Budget observations, not allocations. Keep actual capacities and the complete layouts.
inline auto price_exclusions(const ContextCapacityResolution& r) {
    return std::tie(r.available_after_weights_bytes, r.available_after_startup_bytes,
                    r.planned_slack_bytes);
}
} // namespace ninfer::runtime

