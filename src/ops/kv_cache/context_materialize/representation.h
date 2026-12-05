#pragma once

#include <cuda_bf16.h>
#include <cuda_fp16.h>

namespace ninfer::ops::detail::context_kv {
__host__ __device__ inline __half stored_value(float projection) {
    return __float2half_rn(__bfloat162float(__float2bfloat16_rn(projection)));
}
} // namespace ninfer::ops::detail::context_kv
