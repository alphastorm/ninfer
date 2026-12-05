#pragma once

#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>

namespace ninfer::ops::detail::moe_cuda::nvfp4_h2048 {

// Match red.global.add.v4.f32: flush signed subnormal inputs AND results on every add.
__host__ __device__ inline float slot_add(float a, float b) {
#ifdef __CUDA_ARCH__
    float sum;
    asm("add.rn.ftz.f32 %0, %1, %2;" : "=f"(sum) : "f"(a), "f"(b));
    return sum;
#else
    const auto ftz = [](float x) {
        return std::fpclassify(x) == FP_SUBNORMAL ? std::copysign(0.0f, x) : x;
    };
    return ftz(ftz(a) + ftz(b));
#endif
}

// Expert CTAs own disjoint (slot, token) rows. Missing local experts write nothing.
template <int K>
__host__ __device__ inline float4 sum_a4_row(const float4* planes, int plane_stride,
                                             const int* packed, const int* ids,
                                             const unsigned* physical) {
    float4 sum{};
#pragma unroll
    for (int slot = 0; slot < K; ++slot) {
        if (packed[slot] < 0 || (physical && physical[ids[slot]] == UINT32_MAX)) continue;
        const auto value = planes[slot * plane_stride];
        sum.x = slot_add(sum.x, value.x);
        sum.y = slot_add(sum.y, value.y);
        sum.z = slot_add(sum.z, value.z);
        sum.w = slot_add(sum.w, value.w);
    }
    return sum;
}

} // namespace ninfer::ops::detail::moe_cuda::nvfp4_h2048
