#pragma once

#include "ops/common/cuda/reduce.cuh"

namespace ninfer::ops::common {

// Fault keys outrank every finite score, including across tile/rank merges. Keep
// the ID in the key so threshold selection still receives distinct nonzero keys.
inline constexpr std::uint32_t kNumericalFailureScore = 0xffffffffu;

__device__ __forceinline__ std::uint64_t numerical_failure_key(int id) {
    return (std::uint64_t(kNumericalFailureScore) << 32) | (0xffffffffu - std::uint32_t(id));
}

__device__ __forceinline__ bool is_numerical_failure_key(std::uint64_t key) {
    return (key >> 32) == kNumericalFailureScore;
}

__device__ __forceinline__ std::uint64_t checked_score_id_order_key(float score, int id) {
    return isfinite(score) || id == INT_MAX ? score_id_order_key(score, id)
                                            : numerical_failure_key(id);
}

} // namespace ninfer::ops::common
