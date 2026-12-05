#pragma once

#include "ninfer/ops/sampling.h"
#include "ops/common/cuda/reduce.cuh"
#include "ops/common/numeric/math.h"
#include "ops/reduction/online_softmax.cuh"
#include "ops/sampling/kernels/bf16_key.h"
#include "ops/sampling/kernels/random.cuh"

#include <cuda_bf16.h>
#include <climits>
#include <cstdint>
#include <math_constants.h>

namespace ninfer::ops::sampling_detail {
using namespace common;

inline constexpr int kSamplerCandidateCap         = 20;
inline constexpr int kSparseSpeculativeCandidates = 16;

struct TokenRow {
    const std::int32_t* data = nullptr;
    std::int64_t stride      = 1;

    __host__ __device__ TokenRow() = default;

    __host__ __device__ TokenRow(const std::int32_t* data, std::int64_t stride = 1)
        : data(data), stride(stride) {}

    __device__ std::int32_t operator[](int column) const { return data[column * stride]; }

    __device__ explicit operator bool() const { return data != nullptr; }
};

struct TokenRows {
    const std::int32_t* data   = nullptr;
    std::int64_t column_stride = 1, row_stride = 0;

    int columns = 0;

    __device__ int extent(int requested, int verify_drafts) const {
        return min(max(requested, 0), min(columns, verify_drafts));
    }

    __device__ TokenRow operator[](int row) const {
        return {data ? data + row * row_stride : nullptr, column_stride};
    }
};

inline TokenRows token_rows(const Tensor& tensor) {
    return {static_cast<const std::int32_t*>(tensor.data), tensor.nb[0] / 4, tensor.nb[1] / 4,
            tensor.ne[0]};
}

template <typename T>
struct CandidatePlane {
    const T* data;
    std::int64_t column_stride, row_stride;

    __device__ const T* at(int row, int column) const {
        return data + row * row_stride + column * column_stride;
    }
};

struct SparseProposalView {
    CandidatePlane<int> ids;
    CandidatePlane<float> q;
};

inline SparseProposalView sparse_proposal(const Tensor& ids, const Tensor& q) {
    return {{static_cast<const int*>(ids.data), ids.nb[1] / 4, ids.nb[2] / 4},
            {static_cast<const float*>(q.data), q.nb[1] / 4, q.nb[2] / 4}};
}

template <class S>
__device__ __forceinline__ unsigned long long sampling_expand_bf16_tile_sort_key(unsigned int key,
                                                                                 int tile_start) {
    if (key == 0u) { return 0ull; }
    const unsigned int ordered = key >> S::kSamplingTileIndexBits;
    const int token            = tile_start + static_cast<int>(S::kSamplingTileIndexMask) -
                      static_cast<int>(key & S::kSamplingTileIndexMask);
    const unsigned int bits = (ordered & 0x8000u) ? (ordered ^ 0x8000u) : ((~ordered) & 0xffffu);
    return score_id_order_key(__uint_as_float(bits << 16), token);
}

__device__ __forceinline__ int sampling_candidate_cap(const SamplingConfig& cfg,
                                                      std::int32_t vocab) {
    int cap = kSamplerCandidateCap;
    if (cfg.top_k > 0 && cfg.top_k < cap) { cap = cfg.top_k; }
    if (vocab < cap) { cap = vocab; }
    return cap;
}

__device__ __forceinline__ float sampling_penalized_logit(float raw, const SamplingConfig& cfg,
                                                          int count) {
    if (count > 0) raw -= cfg.presence_penalty;
    if (cfg.frequency_penalty != 0.F) raw -= cfg.frequency_penalty * static_cast<float>(count);
    return raw;
}

__device__ __forceinline__ void
speculative_store_accept_result(TokenRow row_drafts, std::int32_t k, std::int32_t row,
                                std::int32_t accepted_count, std::int32_t terminal_token,
                                std::int32_t* row_tokens, std::int32_t* licensed_counts) {
    for (int i = 0; i <= k; ++i) { row_tokens[i] = 0; }
    for (int i = 0; i < accepted_count; ++i) { row_tokens[i] = row_drafts[i]; }
    row_tokens[accepted_count] = terminal_token;
    licensed_counts[row]       = accepted_count + 1;
}

__device__ __forceinline__ void speculative_sparse_warp_store(TokenRows drafts, int k, int row,
                                                              int accepted_count, int terminal,
                                                              int* licensed_tokens,
                                                              int* licensed_counts) {
    const int lane = threadIdx.x & 31;
    if (lane <= k)
        licensed_tokens[std::int64_t(row) * (k + 1) + lane] = lane < accepted_count
                                                                  ? drafts[row][lane]
                                                              : lane == accepted_count ? terminal
                                                                                       : 0;
    if (lane == 0) { licensed_counts[row] = accepted_count + 1; }
}

} // namespace ninfer::ops::sampling_detail
