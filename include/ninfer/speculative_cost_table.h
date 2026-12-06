#pragma once

#include <cstdint>

namespace ninfer {

enum class SpeculativeCostTablePolicy : std::uint8_t { Error, Adaptive };
enum class SpeculativeCostTableState : std::uint8_t { Unpinned, Captured, Loaded, Degraded };

enum class SpeculativeCostTableRefusal : std::uint8_t {
    TableUnavailable = 1,
    DigestMismatch,
    UnsupportedFormat,
    InvalidTable,
    ProfileMismatch,
    UnattestedRank,
    UnattestedBuild,
    UnattestedDisk,
    UnattestedTransport,
};

[[nodiscard]] constexpr const char*
speculative_cost_table_policy_name(SpeculativeCostTablePolicy policy) noexcept {
    return policy == SpeculativeCostTablePolicy::Adaptive ? "adaptive" : "error";
}

[[nodiscard]] constexpr const char*
speculative_cost_table_state_name(SpeculativeCostTableState state) noexcept {
    switch (state) {
    case SpeculativeCostTableState::Unpinned: return "unpinned";
    case SpeculativeCostTableState::Captured: return "captured";
    case SpeculativeCostTableState::Loaded: return "loaded";
    case SpeculativeCostTableState::Degraded: return "degraded";
    }
    return "unknown";
}

[[nodiscard]] constexpr const char*
speculative_cost_table_refusal_name(SpeculativeCostTableRefusal reason) noexcept {
    switch (reason) {
    case SpeculativeCostTableRefusal::TableUnavailable: return "table_unavailable";
    case SpeculativeCostTableRefusal::DigestMismatch: return "digest_mismatch";
    case SpeculativeCostTableRefusal::UnsupportedFormat: return "unsupported_format";
    case SpeculativeCostTableRefusal::InvalidTable: return "invalid_table";
    case SpeculativeCostTableRefusal::ProfileMismatch: return "profile_mismatch";
    case SpeculativeCostTableRefusal::UnattestedRank: return "unattested_rank";
    case SpeculativeCostTableRefusal::UnattestedBuild: return "unattested_build";
    case SpeculativeCostTableRefusal::UnattestedDisk: return "unattested_disk";
    case SpeculativeCostTableRefusal::UnattestedTransport: return "unattested_transport";
    }
    return "unknown";
}

} // namespace ninfer
