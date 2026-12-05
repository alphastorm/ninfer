#pragma once

#include <cuda_runtime.h>

namespace ninfer::ops::sampling_detail {

// The compact score occupies the high bits; the remaining bits break ties
// by ascending token ID. Exclusion always yields the empty key, even for NaNs.
template <class S>
__host__ __device__ constexpr unsigned int sampling_bf16_tile_sort_key(unsigned int bits,
                                                                        unsigned int tile_index,
                                                                        bool included) {
    if (!included) return 0;
    if ((bits & 0x7fffu) == 0) bits = 0;
    const unsigned int ordered = (bits & 0x7f80u) == 0x7f80u ? 0xffffu
                                 : (bits & 0x8000u) ? ((~bits) & 0xffffu)
                                                    : (bits ^ 0x8000u);
    return (ordered << S::kSamplingTileIndexBits) | (S::kSamplingTileIndexMask - tile_index);
}

} // namespace ninfer::ops::sampling_detail
