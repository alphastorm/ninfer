#include "ops/moe/kernels/cuda/block_scaled/nvfp4/rtx5090/slot_sum.cuh"

#include <array>
#include <string_view>

namespace {
constexpr int T = 17, K = 8;
using ninfer::ops::detail::moe_cuda::nvfp4_h2048::sum_a4_row;

__host__ __device__ bool check_row(float weighted) {
    float4 planes[K * T]{};
    int packed[K]{-1, 0, -1, -1, -1, -1, -1, -1}, ids[K]{};
    // Only the second expert survives the subset mask. Read the last of T grouped rows.
    auto* row = planes + T - 1;
    row[T] = {weighted, -weighted, 0.375f, -0.375f};
    auto sum = sum_a4_row<K>(row, T, packed, ids, nullptr);
    if (sum.x != 0 || sum.y != 0 || sum.z != 0.375f || sum.w != -0.375f) return false;

    // A final-only flush is insufficient: the subnormal cancellation result must
    // disappear before the third normal term arrives.
    packed[0] = packed[2] = 0;
    row[0].x   = 0x1.8p-126f;
    row[T].x   = -0x1p-126f;
    row[2 * T].x = 0x1p-126f;
    return sum_a4_row<K>(row, T, packed, ids, nullptr).x == 0x1p-126f;
}

__global__ void device_witness(float weighted, int* passed) { *passed = check_row(weighted); }
} // namespace

int main(int argc, char** argv) {
    // 256 logits: 87, 0, and -1 for the remaining experts. Normalize the top eight.
    std::array<float, K> logits{87, 0, -1, -1, -1, -1, -1, -1};
    float total = 0;
    for (auto logit : logits) total += std::exp(logit - logits.front());
    const float weight = std::exp(logits[1] - logits.front()) / total;
    const float weighted = weight * 0.375f;
    if (!std::isnormal(weight) || std::fpclassify(weighted) != FP_SUBNORMAL) return 1;
    if (argc == 1) return check_row(weighted) ? 0 : 1;
    if (argc != 2 || std::string_view(argv[1]) != "--gpu") return 1;
    int count;
    if (cudaGetDeviceCount(&count) != cudaSuccess || count == 0) return 77;
    int* device;
    if (cudaMalloc(&device, sizeof(int)) != cudaSuccess) return 1;
    device_witness<<<1, 1>>>(weighted, device);
    int passed = 0;
    const auto status = cudaMemcpy(&passed, device, sizeof(int), cudaMemcpyDeviceToHost);
    return cudaFree(device) == cudaSuccess && status == cudaSuccess && passed ? 0 : 1;
}
