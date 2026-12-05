#include "ninfer/ops/nonfinite.h"
#include "ops/common/host/operands.h"
#include "ops/reduction/finite_storage.h"

namespace ninfer::ops {
namespace {

__global__ void flag_columns(const std::uint16_t* values, int hidden, std::int32_t* flags) {
    values += std::size_t(blockIdx.x) * hidden;
    bool bad = false;
    for (int i = threadIdx.x; i < hidden; i += blockDim.x)
        bad |= common::nonfinite_storage(values[i], false);
    const int any = __syncthreads_or(bad);
    if (!threadIdx.x) flags[blockIdx.x] = any;
}

__global__ void flag_draft_window(common::DraftKVHead planes, int elements, int head_stride,
                                  std::size_t k_stride, std::size_t v_stride, int* flag) {
    const auto head = std::size_t(blockIdx.y) * head_stride;
    planes.key += blockIdx.z * k_stride + head;
    planes.value += blockIdx.z * v_stride + head;
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (__syncthreads_or(i < elements && planes.nonfinite(i)) && !threadIdx.x)
        atomicExch(flag, 1);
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

void check_draft_window(const CyclicKVCacheView& cache, std::int64_t record_offset,
                        std::uint32_t frontier, Tensor flag, CudaExecutionView execution) {
    const auto layer = cache.layer_view(0, {});
    if (layer.storage != KvCacheStorage::BFloat16)
        throw std::invalid_argument("check_draft_window requires BF16 K and FP16 V");
    const auto key = layer.k.tensor(record_offset), value = layer.v.tensor(record_offset);
    common::operand::device(key.device, execution.device(), "check_draft_window", "cache");
    common::operand::tensor(flag, DType::I32, {1}, 4, "check_draft_window", "flag", execution.device());
    // Before the first wrap only the prefix is initialized. After it, every ring
    // slot (but never the per-head padding) belongs to the visible window.
    const int elements = layer.head_dim * std::min(frontier, layer.capacity);
    if (!elements) return;
    const dim3 grid((elements + 255) / 256, layer.num_kv_heads, cache.layer_count());
    flag_draft_window<<<grid, 256, 0, execution.stream()>>>(
        {static_cast<const std::uint16_t*>(key.data), static_cast<const std::uint16_t*>(value.data)},
        elements, layer.head_dim * layer.padded_capacity, layer.k.field.layer_stride / 2,
        layer.v.field.layer_stride / 2, static_cast<int*>(flag.data));
    CUDA_CHECK(cudaGetLastError());
}

} // namespace ninfer::ops
