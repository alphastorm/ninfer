#pragma once

#include <cuda_runtime_api.h>

namespace ninfer::runtime {

// One memory-free warp on an independent stream. Open and close on the bound local worker.
class GpuKeepWarm {
public:
    GpuKeepWarm();
    ~GpuKeepWarm();
    GpuKeepWarm(const GpuKeepWarm&) = delete;
    GpuKeepWarm& operator=(const GpuKeepWarm&) = delete;
    [[nodiscard]] bool pulse() const noexcept;

private:
    cudaStream_t stream_{};
};

} // namespace ninfer::runtime
