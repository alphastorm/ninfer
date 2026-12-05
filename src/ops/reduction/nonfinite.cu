#include "ninfer/ops/nonfinite.h"
#include "ops/common/host/operands.h"

namespace ninfer::ops {
namespace {

__global__ void flag_columns(const std::uint16_t* values, int hidden, std::int32_t* flags) {
    values += std::size_t(blockIdx.x) * hidden;
    bool bad = false;
    for (int i = threadIdx.x; i < hidden; i += blockDim.x)
        bad |= (values[i] & 0x7f80U) == 0x7f80U;
    const int any = __syncthreads_or(bad);
    if (!threadIdx.x) flags[blockIdx.x] = any;
}

} // namespace

void nonfinite_columns(const Tensor& values, Tensor& flags, CudaExecutionView execution) {
    constexpr auto op = "nonfinite_columns";
    const auto hidden = values.ne[0], columns = values.ne[1];
    if (hidden <= 0 || columns <= 0) throw std::invalid_argument("empty nonfinite_columns input");
    common::operand::tensor(values, DType::BF16, {hidden, columns}, 2, op, "values",
                            execution.device());
    common::operand::tensor(flags, DType::I32, {columns}, 4, op, "flags", execution.device());
    common::operand::disjoint(common::operand::range(values, op), common::operand::range(flags, op),
                              op);
    flag_columns<<<columns, 256, 0, execution.stream()>>>(
        static_cast<const std::uint16_t*>(values.data), hidden, static_cast<std::int32_t*>(flags.data));
    CUDA_CHECK(cudaGetLastError());
}

} // namespace ninfer::ops
