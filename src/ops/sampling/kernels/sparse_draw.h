#pragma once

#include <cuda_runtime.h>
#include <cmath>

namespace ninfer::ops::sampling_detail {

// The fallback rank is for addressing the next lattice step only. A missing
// draw never reads a candidate ID and supplies no mass to verification.
struct SparsePick {
    int rank;
    bool present;

    __host__ __device__ static constexpr SparsePick from_rank(int selected) {
        return {selected < 0 ? 0 : selected, selected >= 0};
    }
    __host__ __device__ int token(const int* ids) const { return present ? ids[rank] : 0; }
};

struct SparseMass {
    float sum;

    __host__ __device__ bool valid() const { return sum > 0.0f && std::isfinite(sum); }

    __host__ __device__ float probability(float weight) const {
        return valid() ? weight / sum : 0.0f;
    }
    __host__ __device__ float confidence(bool checked) const {
        return valid() ? 1.0f / sum : (checked ? -1.0f : 0.0f);
    }
};

__host__ __device__ inline bool reject_sparse_proposal(float pd, float qd, float u, bool empty) {
    return empty || !(pd >= qd || u * qd < pd);
}

} // namespace ninfer::ops::sampling_detail
