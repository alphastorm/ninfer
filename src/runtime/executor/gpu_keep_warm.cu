#include "runtime/executor/gpu_keep_warm.h"

#include <stdexcept>
#include <string>

namespace ninfer::runtime {
namespace {

__device__ __forceinline__ unsigned long long global_ns() {
    unsigned long long now;
    asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(now));
    return now;
}

__global__ void idle_pulse() {
    const auto start = global_ns();
    while (global_ns() - start < 3'500'000ULL) {}
}

} // namespace

GpuKeepWarm::GpuKeepWarm() {
    const auto err = cudaStreamCreateWithFlags(&stream_, cudaStreamNonBlocking);
    if (err != cudaSuccess) throw std::runtime_error(std::string("GPU keep-warm stream: ") +
                                                     cudaGetErrorString(err));
}

GpuKeepWarm::~GpuKeepWarm() {
    (void)cudaStreamDestroy(stream_);
}

bool GpuKeepWarm::pulse() const noexcept {
    const auto err = cudaStreamQuery(stream_);
    if (err == cudaErrorNotReady) {
        // Never queue a second spin or let the next model launch inherit NotReady.
        (void)cudaGetLastError();
        return true;
    }
    if (err != cudaSuccess) return false;
    idle_pulse<<<1, 32, 0, stream_>>>();
    return cudaGetLastError() == cudaSuccess;
}

} // namespace ninfer::runtime
