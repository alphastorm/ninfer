#include "models/qwen4/program/durable_rank.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <latch>
#include <thread>

// Model the CUDA runtime boundary only. Copies become visible at stream retirement, not
// enqueue. Both routes use the real rank factory, record bounds, windows and teardown.
struct CUstream_st {
    void* dst = nullptr;
    const void* src = nullptr;
    std::size_t bytes = 0;
};
namespace {
std::latch enqueued(1), retire(1);
bool fail_completion = false;
}
extern "C" {
cudaError_t cudaGetDeviceCount(int* count) { *count = 1; return cudaSuccess; }
cudaError_t cudaSetDevice(int) { return cudaSuccess; }
cudaError_t cudaGetDevice(int* device) { *device = 0; return cudaSuccess; }
cudaError_t cudaSetDeviceFlags(unsigned) { return cudaSuccess; }
cudaError_t cudaGetDeviceProperties(cudaDeviceProp* props, int) {
    *props = {}; props->multiProcessorCount = 1; return cudaSuccess;
}
cudaError_t cudaStreamCreateWithFlags(cudaStream_t* stream, unsigned) {
    *stream = new CUstream_st{}; return cudaSuccess;
}
cudaError_t cudaStreamIsCapturing(cudaStream_t, cudaStreamCaptureStatus* status) {
    *status = cudaStreamCaptureStatusNone; return cudaSuccess;
}
cudaError_t cudaStreamGetDevice(cudaStream_t, int* device) { *device = 0; return cudaSuccess; }
cudaError_t cudaStreamDestroy(cudaStream_t s) {
    if (s->bytes) std::terminate();
    delete s; return cudaSuccess;
}
cudaError_t cudaMalloc(void** p, std::size_t n) {
    *p = std::malloc(n); return *p ? cudaSuccess : cudaErrorMemoryAllocation;
}
cudaError_t cudaMallocHost(void** p, std::size_t n) { return cudaMalloc(p, n); }
cudaError_t cudaFree(void* p) { std::free(p); return cudaSuccess; }
cudaError_t cudaFreeHost(void* p) { std::free(p); return cudaSuccess; }
cudaError_t cudaMemcpyAsync(void* dst, const void* src, std::size_t n, cudaMemcpyKind kind,
                            cudaStream_t s) {
    if (kind != cudaMemcpyDeviceToHost || s->bytes) std::terminate();
    *s = {dst, src, n};
    return cudaSuccess;
}
cudaError_t cudaStreamSynchronize(cudaStream_t s) {
    if (!s->bytes) return cudaSuccess;
    if (!fail_completion) { enqueued.count_down(); retire.wait(); }
    std::memcpy(s->dst, s->src, s->bytes);
    *s = {};
    return fail_completion ? cudaErrorLaunchFailure : cudaSuccess;
}
}

int main() {
    using namespace ninfer;
    using namespace models::qwen4;
    using namespace models::context;
    try {
        std::array<std::byte, 64> expected{};
        for (unsigned i = 0; i < expected.size(); ++i) expected[i] = std::byte(i ^ 0xa5);
        auto device = std::make_unique<DeviceContext>();
        auto backing = std::make_shared<RankContextBacking>(device->device(), expected.size());
        backing->host = PinnedHostBuffer(expected.size());
        std::weak_ptr life = backing;
        auto factory = make_durable_rank(*device, backing);
        auto scope = factory->borrow(11);
        ContextRecordBinding b{{0, ContextMemory::Host}, {0, 1, 1}, 16, 32, 1};
        std::memcpy(scope->host_destination(b).data(), expected.data() + 16, 32);
        std::memcpy(backing->gpu.data(), expected.data(), expected.size());
        auto window = scope->window();
        scope->read(b, 19, window);
        if (!std::equal(window.begin(), window.end(), expected.begin() + 35))
            throw std::runtime_error("Host read consumed the wrong record cells");
        try {
            scope->read(b, 22, window);
            throw std::logic_error("read beyond leased record");
        } catch (const std::out_of_range&) {}
        b.domain.memory = ContextMemory::Device;
        std::fill(window.begin(), window.end(), std::byte{});
        fail_completion = true;
        bool failed = false;
        try { scope->read(b, 0, window); } catch (const std::runtime_error&) { failed = true; }
        if (!failed) throw std::runtime_error("copy completion error lost");
        fail_completion = false;
        auto operation = std::make_unique<DurableIo>(std::move(scope));
        std::thread copy([&] {
            auto running = operation->start();
            operation->read(b, 19, window);
        });
        enqueued.wait();
        bool busy = false;
        try { (void)factory->borrow(11); }
        catch (const durable::Error& e) { busy = e.reason == runtime::DurableReason::TransactionBusy; }
        factory.reset();
        backing.reset();
        device.reset();
        operation->cancel(); // accepted DMA still owns both endpoints
        retire.count_down();
        operation->retire();
        copy.join();
        if (!busy || life.expired() || !std::equal(window.begin(), window.end(), expected.begin() + 35))
            throw std::runtime_error("teardown invalidated accepted copy or reused its window");
        bool cancelled = false;
        try { operation->read(b, 0, window); }
        catch (const durable::Error& e) { cancelled = e.reason == runtime::DurableReason::Cancelled; }
        operation.reset();
        if (!cancelled || !life.expired()) throw std::runtime_error("cancelled scope leaked backing");
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
