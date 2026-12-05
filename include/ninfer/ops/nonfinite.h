#pragma once

#include "core/device.h"
#include "core/tensor.h"
#include "core/cyclic_kv_cache.h"

namespace ninfer::ops {

// BF16 values [H,N] -> I32 flags [N]. A flag is one iff the column contains
// an infinity or NaN. Contiguous, disjoint device tensors; no workspace.
void nonfinite_columns(const Tensor& values, Tensor& flags, CudaExecutionView execution);

// OR a row's live materialized BF16 K / FP16 V window into its existing I32 flag.
void check_draft_window(const CyclicKVCacheView& cache, std::int64_t record_offset,
                        std::uint32_t frontier, Tensor flag, CudaExecutionView execution);

} // namespace ninfer::ops
