#pragma once

#include "core/price_refusal.h"
#include "ninfer/types.h"

namespace ninfer::runtime {

enum class CalibrationMode { Adaptive, Capture };

template <class Attest>
std::optional<price_profile::Refusal> collect_price_attestation(Attest&& attest) {
    try {
        attest();
        return {};
    } catch (const price_profile::Refusal& error) {
        return error;
    }
}

// The requested pin stays in EngineOptions; only weights from a successful pin
// can enter the session. Calibration runs outside the refusal catch.
template <class Pin, class Calibrate>
void prepare_speculative_costs(const EngineOptions& engine,
                               const std::optional<price_profile::Refusal>& rank_refusal,
                               SpeculativeStartupSummary& summary, Pin&& pin, Calibrate&& calibrate) {
    using State = SpeculativeCostTableState;
    const auto& input = engine.speculative_cost_table;
    const bool capture = !engine.save_speculative_cost_table.empty();
    if (!input.path.empty()) {
        summary.on_refusal      = input.on_refusal;
        summary.expected_sha256 = input.sha256;
        try {
            if (rank_refusal) throw *rank_refusal;
            summary.loaded_sha256 = pin();
            summary.state         = State::Loaded;
            summary.costs_pinned  = true;
            return;
        } catch (const price_profile::Refusal& error) {
            if (input.on_refusal != SpeculativeCostTablePolicy::Adaptive) throw;
            summary.state          = State::Degraded;
            summary.refusal_reason = error.reason();
        }
    } else if (rank_refusal) {
        throw *rank_refusal;
    }
    calibrate(capture ? CalibrationMode::Capture : CalibrationMode::Adaptive);
    if (capture) {
        pin();
        summary.state        = State::Captured;
        summary.costs_pinned = true;
    }
}

} // namespace ninfer::runtime
