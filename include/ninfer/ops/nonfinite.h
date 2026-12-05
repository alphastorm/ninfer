#pragma once

#include "core/device.h"
#include "core/tensor.h"

namespace ninfer::ops {

// BF16 values [H,N] -> I32 flags [N]. A flag is one iff the column contains
// an infinity or NaN. Contiguous, disjoint device tensors; no workspace.
void nonfinite_columns(const Tensor& values, Tensor& flags, CudaExecutionView execution);

} // namespace ninfer::ops
