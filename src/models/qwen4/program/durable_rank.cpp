#include "models/qwen4/program/durable_rank.h"
#include "core/transfer.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace ninfer::models::qwen4 {
namespace {
using context::durable::Error;
using runtime::DurableReason;

struct CopyResources {
    CopyResources(const DeviceContext& device, std::shared_ptr<RankContextBacking> backing)
        : backing(std::move(backing)), stream(device), view(device.execution_view(stream.stream())) {}
    std::shared_ptr<RankContextBacking> backing;
    CudaStream stream;
    CudaExecutionView view;
    std::atomic_flag busy{};
};

class Scope final : public DurableTransfer {
public:
    Scope(std::shared_ptr<CopyResources> resources, std::size_t bytes)
        : resources_(std::move(resources)), window_(bytes) {}
    ~Scope() override {
        window_ = {};
        resources_->busy.clear(std::memory_order_release);
    }

    std::span<std::byte> window() noexcept override {
        return {static_cast<std::byte*>(window_.data()), window_.size()};
    }

    void read(context::ContextRecordBinding b, std::uint64_t offset,
              std::span<std::byte> destination) override {
        const auto source = record(b).subspan(offset, destination.size());
        // WP7 only requests initialized runs into a slice of this operation's window.
        const auto base = reinterpret_cast<std::uintptr_t>(window_.data());
        const auto dest = reinterpret_cast<std::uintptr_t>(destination.data());
        if (dest < base || dest - base > window_.size() ||
            destination.size() > window_.size() - (dest - base))
            throw std::logic_error("checkpoint read exceeds its pinned window");
        if (source.device == Device::cpu())
            std::memcpy(destination.data(), source.data, destination.size());
        else
            // Synchronously retires the dedicated stream, including before reporting a
            // completion error. No pending DMA on the writer's buffer at return.
            copy_bytes(window_.span().subspan(dest - base, destination.size()), source,
                       resources_->view);
    }

    std::span<std::byte> host_destination(context::ContextRecordBinding b) override {
        if (b.domain.memory != context::ContextMemory::Host)
            throw std::logic_error("checkpoint import requires a provisional Host record");
        const auto dst = record(b);
        return {static_cast<std::byte*>(dst.data), dst.bytes};
    }

private:
    MemorySpan record(context::ContextRecordBinding b) const {
        if (b.domain.rank || b.offset < 0 || !b.bytes || !b.allocation.valid())
            throw std::logic_error("invalid local checkpoint binding");
        auto& arenas = *resources_->backing;
        return (b.domain.memory == context::ContextMemory::Host ? arenas.host.span()
                                                                : arenas.gpu.span())
            .subspan(b.offset, b.bytes);
    }
    std::shared_ptr<CopyResources> resources_;
    PinnedHostBuffer window_;
};

class Rank final : public DurableRank {
public:
    Rank(const DeviceContext& d, std::shared_ptr<RankContextBacking> arenas)
        : resources_(std::make_shared<CopyResources>(d, std::move(arenas))) {}
    std::unique_ptr<DurableTransfer> borrow(std::size_t limit) override {
        if (!limit) throw Error(DurableReason::StagingLimit, "empty checkpoint window");
        if (resources_->busy.test_and_set(std::memory_order_acquire))
            throw Error(DurableReason::TransactionBusy, "rank checkpoint window in use");
        try {
            return std::make_unique<Scope>(resources_, std::min<std::size_t>(limit, 1U << 20));
        } catch (...) {
            resources_->busy.clear(std::memory_order_release);
            throw;
        }
    }
private:
    std::shared_ptr<CopyResources> resources_;
};
} // namespace

std::shared_ptr<DurableRank> make_durable_rank(const DeviceContext& d,
                                               std::shared_ptr<RankContextBacking> arenas) {
    return std::make_shared<Rank>(d, std::move(arenas));
}
} // namespace ninfer::models::qwen4
