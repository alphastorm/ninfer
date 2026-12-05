#pragma once

#include "models/common/context/durable_codec.h"
#include <mutex>

namespace ninfer::models::qwen4 {
class DurableTransfer : public context::durable::RecordTransfer {
public:
    [[nodiscard]] virtual std::span<std::byte> window() noexcept = 0;
};

// Only the local rank can issue a scope. The session sees a weak factory, not a Program
// pointer. Each scope owns the two backing arenas and all of its copy resources.
class DurableRank {
public:
    virtual ~DurableRank() = default;
    [[nodiscard]] virtual std::unique_ptr<DurableTransfer> borrow(std::size_t limit) = 0;
};

// The worker owns the lease and all directory RAII. Only a single I/O call uses its frozen
// plan. Cancellation is nonblocking; final retirement joins that call before dropping pins.
class DurableIo final : public context::durable::RecordTransfer {
public:
    explicit DurableIo(std::unique_ptr<DurableTransfer> transfer) : transfer_(std::move(transfer)) {}
    std::unique_lock<std::mutex> start() {
        std::unique_lock lock(mutex_);
        check();
        if (std::exchange(started_, true))
            throw std::logic_error("checkpoint I/O is single pass");
        return lock;
    }
    void cancel() noexcept { stop_.request_stop(); }
    void retire() noexcept { cancel(); std::lock_guard join(mutex_); }
    std::stop_token stop_token() const noexcept { return stop_.get_token(); }
    bool cancelled() const noexcept { return stop_.stop_requested(); }
    void check() const {
        if (cancelled())
            throw context::durable::Error(runtime::DurableReason::Cancelled, "checkpoint cancelled");
    }
    std::span<std::byte> window() { return transfer_->window(); }
    void read(context::ContextRecordBinding b, std::uint64_t offset,
              std::span<std::byte> destination) override {
        check();
        transfer_->read(b, offset, destination);
    }
    std::span<std::byte> host_destination(context::ContextRecordBinding b) override {
        check();
        return transfer_->host_destination(b);
    }
private:
    std::unique_ptr<DurableTransfer> transfer_;
    std::stop_source stop_;
    std::mutex mutex_;
    bool started_ = false;
};
} // namespace ninfer::models::qwen4
