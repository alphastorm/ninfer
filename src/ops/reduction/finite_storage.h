#pragma once

#include <cuda_runtime.h>
#include <cstdint>

namespace ninfer::ops::common {

__host__ __device__ constexpr bool nonfinite_storage(std::uint16_t word, bool fp16) {
    const unsigned exponent = fp16 ? 0x7c00U : 0x7f80U;
    return (word & exponent) == exponent;
}

// One head in each materialized plane. The two storage formats intentionally differ.
struct DraftKVHead {
    const std::uint16_t* key;
    const std::uint16_t* value;

    __host__ __device__ bool nonfinite(int element) const {
        return nonfinite_storage(key[element], false) || nonfinite_storage(value[element], true);
    }
};

} // namespace ninfer::ops::common
