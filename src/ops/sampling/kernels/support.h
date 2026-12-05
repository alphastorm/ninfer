#pragma once

#include "ninfer/ops/sampling.h"
#include "ops/common/numeric/math.h"
#include <limits>

namespace ninfer::ops::sampling_detail {

// An ordered FP32 field is strictly between the encodings of -Inf and +Inf
// iff it is finite. Inspect the global winner, not each local shard's winner.
__host__ __device__ constexpr bool usable_winner(unsigned long long key, bool checked) {
    const auto score = static_cast<unsigned>(key >> 32);
    return key && (!checked || (score > 0x007fffffu && score < 0xff800000u));
}

__host__ __device__ inline float sampling_score_offset(const SamplingConfig& cfg, float score,
                                                       float maximum, float inverse, float scaled_max) {
    if (!cfg.check_numerics) return score * inverse - scaled_max;
    if (score == maximum) return 0.0f;
    if (!std::isfinite(score)) return -std::numeric_limits<float>::infinity();
    // If the fused subtraction already centers the maximum exactly, retain the
    // established rounding on the other scores too. Otherwise center before scaling.
    return fmaf(maximum, inverse, -scaled_max) == 0.0f ? score * inverse - scaled_max
                                                       : common::scaled_score_difference(
                                                             score, maximum, cfg.temperature);
}

// Applies min_p / top_p truncation and renormalizes a nonempty support.
__host__ __device__ inline void sampling_finalize_support_weights(const SamplingConfig& cfg,
                                                                  float* prob, int* n_support, int n) {
    float sum = 0.0f;
    for (int j = 0; j < n; ++j) { sum += prob[j]; }
    const float e0           = prob[0];
    const float min_p_thresh = (cfg.min_p > 0.0f) ? cfg.min_p * e0 : -1.0f;
    const bool top_p_active  = (cfg.top_p < 1.0f);
    const float top_p_target = cfg.top_p * sum;
    float cum                = 0.0f;
    int support              = 0;
    for (int j = 0; j < n; ++j) {
        if (min_p_thresh >= 0.0f && prob[j] < min_p_thresh) { break; }
        cum += prob[j];
        support = j + 1;
        if (top_p_active && cum >= top_p_target) { break; }
    }
    if (support < 1) { support = 1; }
    float ssum = 0.0f;
    for (int j = 0; j < support; ++j) { ssum += prob[j]; }
    const float inv = 1.0f / ssum;
    for (int j = 0; j < support; ++j) { prob[j] *= inv; }
    *n_support = support;
}

// Inverse-CDF pick over normalized weights, optionally excluding a rejected draft.
__host__ __device__ inline int sampling_pick_from_support(const int* cand_idx, const float* prob,
                                                          int n, int exclude, float u) {
    float mass = 0.0f;
    for (int j = 0; j < n; ++j) {
        if (cand_idx[j] == exclude) { continue; }
        mass += prob[j];
    }
    if (mass <= 0.0f) { return cand_idx[0]; }
    const float goal = u * mass;
    float acc        = 0.0f;
    int picked       = -1;
    for (int j = 0; j < n; ++j) {
        if (cand_idx[j] == exclude) { continue; }
        acc += prob[j];
        picked = cand_idx[j];
        if (goal < acc) { return picked; }
    }
    return picked;
}

} // namespace ninfer::ops::sampling_detail
