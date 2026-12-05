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

__global__ void flag_records(common::DraftKVHead records, int extent, int width, int layers,
                             const int* valid, int* flags) {
    const int t = blockIdx.x, b = blockIdx.y, column = b * width + t;
    bool bad = false;
    if (t < valid[b]) {
        const auto layer_stride = std::size_t(extent) * width * gridDim.y;
        records.key += std::size_t(column) * extent;
        records.value += std::size_t(column) * extent;
        for (int l = 0; l < layers; ++l) {
            const common::DraftKVHead plane{records.key + l * layer_stride, records.value + l * layer_stride};
            for (int i = threadIdx.x; i < extent; i += blockDim.x) bad |= plane.nonfinite(i);
        }
    }
    const int any = __syncthreads_or(bad);
    if (!threadIdx.x) flags[column] = any;
}

__global__ void copy_records(common::DraftKVHead records, int head_dim, int heads, int capacity,
                             int padded, const int* positions, const int* accepted,
                             const std::int64_t* offsets, std::uint16_t* key, std::uint16_t* value,
                             std::size_t key_stride, std::size_t value_stride) {
    const int t = blockIdx.x, b = blockIdx.y, l = blockIdx.z;
    if (t >= accepted[b]) return;
    const auto column = b * gridDim.x + t;
    const auto from = (std::size_t(l) * gridDim.y * gridDim.x + column) * head_dim * heads;
    const auto base = offsets[b] / 2 + (positions[column] % capacity) * head_dim;
    for (int i = threadIdx.x; i < head_dim * heads; i += blockDim.x) {
        const auto to = base + (i / head_dim) * padded * head_dim + i % head_dim;
        key[l * key_stride + to] = records.key[from + i];
        value[l * value_stride + to] = records.value[from + i];
    }
}

void require_records(Tensor key, Tensor value, Tensor counts, Device device) {
    const auto shape = {key.ne[0], key.ne[1], key.ne[2], key.ne[3]};
    if (std::ranges::any_of(shape, [](int n) { return n <= 0; }))
        throw std::invalid_argument("empty draft records");
    common::operand::tensor(key, DType::BF16, shape, 2, "draft_records", "keys", device);
    common::operand::tensor(value, DType::FP16, shape, 2, "draft_records", "values", device);
    common::operand::tensor(counts, DType::I32, {key.ne[2]}, 4, "draft_records", "counts", device);
}
} // namespace

void check_draft_records(Tensor key, Tensor value, Tensor valid, Tensor flags,
                         CudaExecutionView execution) {
    require_records(key, value, valid, execution.device());
    common::operand::tensor(flags, DType::I32, {key.ne[1], key.ne[2]}, 4,
                            "check_draft_records", "flags", execution.device());
    flag_records<<<dim3(key.ne[1], key.ne[2]), 256, 0, execution.stream()>>>(
        {static_cast<const std::uint16_t*>(key.data), static_cast<const std::uint16_t*>(value.data)},
        key.ne[0], key.ne[1], key.ne[3], static_cast<const int*>(valid.data),
        static_cast<int*>(flags.data));
    CUDA_CHECK(cudaGetLastError());
}

void commit_draft_records(Tensor key, Tensor value, Tensor positions, Tensor accepted,
                          const CyclicKVCacheView& cache, Tensor destinations,
                          CudaExecutionView execution) {
    const auto layer = cache.layer_view(0, destinations);
    require_records(key, value, accepted, execution.device());
    if (layer.storage != KvCacheStorage::BFloat16 || key.ne[0] != layer.head_dim * layer.num_kv_heads ||
        std::uint32_t(key.ne[3]) != cache.layer_count() || layer.device() != execution.device())
        throw std::invalid_argument("commit_draft_records: incompatible ring");
    common::operand::tensor(positions, DType::I32, {key.ne[1], key.ne[2]}, 4,
                            "commit_draft_records", "positions", execution.device());
    common::operand::tensor(destinations, DType::I64, {key.ne[2]}, 8,
                            "commit_draft_records", "destinations", execution.device());
    copy_records<<<dim3(key.ne[1], key.ne[2], key.ne[3]), 256, 0, execution.stream()>>>(
        {static_cast<const std::uint16_t*>(key.data), static_cast<const std::uint16_t*>(value.data)},
        layer.head_dim, layer.num_kv_heads, layer.capacity, layer.padded_capacity,
        static_cast<const int*>(positions.data), static_cast<const int*>(accepted.data),
        static_cast<const std::int64_t*>(destinations.data),
        common::operand::state_field_base<std::uint16_t>(layer.k),
        common::operand::state_field_base<std::uint16_t>(layer.v), layer.k.field.layer_stride / 2,
        layer.v.field.layer_stride / 2);
    CUDA_CHECK(cudaGetLastError());
}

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
