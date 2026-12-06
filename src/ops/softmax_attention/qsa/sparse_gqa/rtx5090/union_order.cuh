#pragma once

#include <cuda_runtime.h>

namespace ninfer::ops::detail::qsa {

// The block sort operates on registers and returns striped keys and their associated masks.
// Empty hash slots (-1) sort after every live logical ID as unsigned keys.
template <int Threads, int Slots, class Block, class Sort>
__device__ void emit_ordered_union(int tid, const int (&ids)[Slots], const unsigned (&masks)[Slots],
                                   Block* output, int count, Sort sort) {
    static_assert(Slots % Threads == 0);
    constexpr int items = Slots / Threads;
    unsigned keys[items], values[items];
#pragma unroll
    for (int i = 0; i < items; ++i) {
        keys[i]   = unsigned(ids[tid + i * Threads]);
        values[i] = masks[tid + i * Threads];
    }
    sort(keys, values);
#pragma unroll
    for (int i = 0; i < items; ++i) {
        const int rank = tid + i * Threads;
        if (rank < count) output[rank] = {int(keys[i]), values[i]};
    }
}

} // namespace ninfer::ops::detail::qsa
