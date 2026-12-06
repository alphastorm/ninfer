#ifndef _GNU_SOURCE
#    define _GNU_SOURCE
#endif

#include "runtime/platform/linux/io_uring_checkpoint_backend.h"
#include "core/io/durable_file.h"

#include <linux/fs.h>
#include <linux/io_uring.h>
#include <linux/stat.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>

#include <fcntl.h>
#include <unistd.h>

#if defined(NINFER_IO_URING_TESTING)
#include <functional>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef STATX_DIOALIGN
#define STATX_DIOALIGN 0x00002000U
#endif

namespace ninfer::runtime {
namespace {
constexpr unsigned kRequestedRingEntries = 16;
constexpr std::size_t kIoQueueDepth = 8;
constexpr std::size_t kDirectChunkBytes = 4U * 1024U * 1024U;
constexpr std::size_t kMaximumDioAlignment = 1U * 1024U * 1024U;
static_assert(kRequestedRingEntries < 32);

#if defined(NINFER_IO_URING_TESTING)
using TestRead = std::function<void(int, std::span<const ContinuationCheckpointReadRequest>)>;
std::atomic<bool> fail_next_submitted_batch{false};
std::atomic<bool> fail_next_handle_allocation{false};
thread_local IoUringCheckpointTeardownEvidence* teardown_evidence = nullptr;
thread_local bool fail_submit_followup = false;
#endif
[[noreturn]] void throw_system_error(std::string_view operation, int error) {
    throw std::system_error(error, std::generic_category(), std::string(operation));
}

[[noreturn]] void throw_last_error(std::string_view operation) {
    throw_system_error(operation, errno);
}

int submit_io_uring(int ring_fd, unsigned submissions) {
#if defined(NINFER_IO_URING_TESTING)
    if (std::exchange(fail_submit_followup, false)) {
        errno = EIO;
        return -1;
    }
    if (submissions > 1 && fail_next_submitted_batch.exchange(false, std::memory_order_acq_rel)) {
        const int partial = static_cast<int>(
            ::syscall(SYS_io_uring_enter, ring_fd, submissions - 1U, 0U, 0U, nullptr, 0U));
        if (partial > 0) { fail_submit_followup = true; }
        return partial;
    }
#endif
    const int result =
        static_cast<int>(::syscall(SYS_io_uring_enter, ring_fd, submissions, 0U, 0U, nullptr, 0U));
#if defined(NINFER_IO_URING_TESTING)
    if (teardown_evidence != nullptr && result > 0) {
        teardown_evidence->accepted += static_cast<unsigned>(result);
    }
#endif
    return result;
}

class UniqueFd {
public:
    UniqueFd() = default;

    explicit UniqueFd(int fd) noexcept : fd_(fd) {}

    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&)            = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }

    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) { ::close(fd_); }
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

struct RingRequest {
    std::uint8_t opcode       = 0;
    int fd                    = -1;
    std::uint64_t offset      = 0;
    void* address             = nullptr;
    std::uint32_t length      = 0;
    std::uint32_t fsync_flags = 0;
};

class NativeIoUring {
public:
    NativeIoUring() = default;

    ~NativeIoUring() { reset(); }

    NativeIoUring(const NativeIoUring&)            = delete;
    NativeIoUring& operator=(const NativeIoUring&) = delete;

    void initialize() {
        if (ring_fd_) { throw std::runtime_error("io_uring is already initialized"); }

        io_uring_params params{};
        const int fd =
            static_cast<int>(::syscall(SYS_io_uring_setup, kRequestedRingEntries, &params));
        if (fd < 0) { throw_last_error("io_uring_setup"); }
        ring_fd_.reset(fd);

        // A failed batch may need its original CQEs and one cancel CQE per accepted
        // original at the same time. Never initialize a ring that can drop either.
        if (params.sq_entries < kRequestedRingEntries || params.cq_entries < 2 * kRequestedRingEntries) {
            reset();
            throw std::runtime_error("io_uring returned invalid queue dimensions");
        }

        sq_ring_bytes_ = params.sq_off.array + params.sq_entries * sizeof(std::uint32_t);
        cq_ring_bytes_ = params.cq_off.cqes + params.cq_entries * sizeof(io_uring_cqe);
        sqes_bytes_    = params.sq_entries * sizeof(io_uring_sqe);

        if ((params.features & IORING_FEAT_SINGLE_MMAP) != 0U) {
            sq_ring_bytes_ = std::max(sq_ring_bytes_, cq_ring_bytes_);
            sq_ring_       = ::mmap(nullptr, sq_ring_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED,
                                    ring_fd_.get(), IORING_OFF_SQ_RING);
            if (sq_ring_ == MAP_FAILED) {
                sq_ring_        = nullptr;
                const int error = errno;
                reset();
                throw_system_error("mmap io_uring shared rings", error);
            }
            cq_ring_       = sq_ring_;
            cq_ring_bytes_ = sq_ring_bytes_;
            single_mmap_   = true;
        } else {
            sq_ring_ = ::mmap(nullptr, sq_ring_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED,
                              ring_fd_.get(), IORING_OFF_SQ_RING);
            if (sq_ring_ == MAP_FAILED) {
                sq_ring_        = nullptr;
                const int error = errno;
                reset();
                throw_system_error("mmap io_uring submission ring", error);
            }
            cq_ring_ = ::mmap(nullptr, cq_ring_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED,
                              ring_fd_.get(), IORING_OFF_CQ_RING);
            if (cq_ring_ == MAP_FAILED) {
                cq_ring_        = nullptr;
                const int error = errno;
                reset();
                throw_system_error("mmap io_uring completion ring", error);
            }
        }

        sqes_map_ = ::mmap(nullptr, sqes_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd_.get(),
                           IORING_OFF_SQES);
        if (sqes_map_ == MAP_FAILED) {
            sqes_map_       = nullptr;
            const int error = errno;
            reset();
            throw_system_error("mmap io_uring submission entries", error);
        }

        auto* sq_base = static_cast<std::byte*>(sq_ring_);
        sq_head_      = reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.head);
        sq_tail_      = reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.tail);
        sq_mask_      = reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.ring_mask);
        sq_entries_   = reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.ring_entries);
        sq_array_     = reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.array);
        sqes_         = static_cast<io_uring_sqe*>(sqes_map_);

        auto* cq_base = static_cast<std::byte*>(cq_ring_);
        cq_head_      = reinterpret_cast<std::uint32_t*>(cq_base + params.cq_off.head);
        cq_tail_      = reinterpret_cast<std::uint32_t*>(cq_base + params.cq_off.tail);
        cq_mask_      = reinterpret_cast<std::uint32_t*>(cq_base + params.cq_off.ring_mask);
        cq_entries_   = reinterpret_cast<std::uint32_t*>(cq_base + params.cq_off.ring_entries);
        cqes_         = reinterpret_cast<io_uring_cqe*>(cq_base + params.cq_off.cqes);
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return sq_entries_ == nullptr ? 0 : *sq_entries_;
    }

    [[nodiscard]] bool available() const noexcept { return static_cast<bool>(ring_fd_); }

    void execute(std::span<const RingRequest> requests, std::span<std::int32_t> results) {
        try {
            execute_unchecked(requests, results);
        } catch (...) {
            // Retire accepted requests by CQE before caller storage unwinds. close(2) alone
            // is not a join: kernel io_ring_ctx_wait_and_kill schedules asynchronous exit work.
            reset();
            throw;
        }
    }

    void execute_unchecked(std::span<const RingRequest> requests, std::span<std::int32_t> results) {
        if (requests.empty() || requests.size() != results.size()) {
            throw std::runtime_error("io_uring request/result batch is invalid");
        }
        if (requests.size() > capacity() || requests.size() > kRequestedRingEntries) {
            throw std::runtime_error("io_uring request batch exceeds the queue capacity");
        }
        if (next_batch_id_ == std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("io_uring completion batch identity is exhausted");
        }
        const std::uint32_t batch_id  = ++next_batch_id_;
        const std::uint64_t batch_tag = static_cast<std::uint64_t>(batch_id) << 32U;

        const std::uint32_t head = std::atomic_ref(*sq_head_).load(std::memory_order_acquire);
        const std::uint32_t tail = std::atomic_ref(*sq_tail_).load(std::memory_order_relaxed);
        if (requests.size() > static_cast<std::size_t>(*sq_entries_ - (tail - head))) {
            throw std::runtime_error("io_uring submission queue still has outstanding work");
        }

        for (std::size_t index = 0; index < requests.size(); ++index) {
            const std::uint32_t sqe_index = (tail + static_cast<std::uint32_t>(index)) & *sq_mask_;
            io_uring_sqe& sqe             = sqes_[sqe_index];
            std::memset(&sqe, 0, sizeof(sqe));
            const RingRequest& request = requests[index];
            sqe.opcode                 = request.opcode;
            sqe.fd                     = request.fd;
            sqe.off                    = request.offset;
            sqe.addr                   = reinterpret_cast<std::uint64_t>(request.address);
            sqe.len                    = request.length;
            sqe.fsync_flags            = request.fsync_flags;
            sqe.user_data              = batch_tag | (index + 1U);
#if defined(NINFER_IO_URING_TESTING)
            // A real timeout holds the following regular-file read in the kernel.
            if (teardown_evidence != nullptr && index == 0) {
                sqe.flags = IOSQE_IO_HARDLINK;
            }
#endif
            sq_array_[(tail + static_cast<std::uint32_t>(index)) & *sq_mask_] = sqe_index;
            results[index] = std::numeric_limits<std::int32_t>::min();
        }
        batch_start_ = tail;
        batch_size_ = static_cast<unsigned>(requests.size());
        outstanding_ = (1U << batch_size_) - 1U;
        std::atomic_ref(*sq_tail_).store(tail + static_cast<std::uint32_t>(requests.size()),
                                         std::memory_order_release);

        std::size_t submitted = 0;
        while (submitted < requests.size()) {
            const unsigned remaining = static_cast<unsigned>(requests.size() - submitted);
            const int result         = submit_io_uring(ring_fd_.get(), remaining);
            if (result < 0) {
                if (errno == EINTR) { continue; }
                throw_last_error("io_uring_enter submit");
            }
            if (result == 0 || static_cast<unsigned>(result) > remaining) {
                throw std::runtime_error("invalid io_uring submission count");
            }
            submitted += static_cast<std::size_t>(result);
        }
#if defined(NINFER_IO_URING_TESTING)
        if (teardown_evidence != nullptr) {
            const std::uint32_t ready =
                std::atomic_ref(*cq_tail_).load(std::memory_order_acquire) -
                std::atomic_ref(*cq_head_).load(std::memory_order_relaxed);
            teardown_evidence->pending_at_failure =
                teardown_evidence->accepted - ready;
            throw_system_error("injected failure with delayed read accepted", EIO);
        }
#endif

        std::size_t completed = 0;
        while (completed < requests.size()) {
            std::uint32_t cq_head = std::atomic_ref(*cq_head_).load(std::memory_order_relaxed);
            const std::uint32_t cq_tail =
                std::atomic_ref(*cq_tail_).load(std::memory_order_acquire);
            while (cq_head != cq_tail && completed < requests.size()) {
                const io_uring_cqe& cqe = cqes_[cq_head & *cq_mask_];
                std::uint64_t key = cqe.user_data;
                if ((key >> 32U) != batch_id || (key & 0xffffffffULL) == 0 ||
                    (key & 0xffffffffULL) > requests.size()) {
                    throw std::runtime_error("io_uring returned an unknown completion key");
                }
                const std::size_t index =
                    static_cast<std::size_t>((key & 0xffffffffULL) - 1U);
                const std::uint32_t bit = 1U << index;
                if ((outstanding_ & bit) == 0) {
                    throw std::runtime_error("io_uring returned a duplicate completion");
                }
                outstanding_ &= ~bit;
                results[index]  = cqe.res;
                ++completed;
#if defined(NINFER_IO_URING_TESTING)
                if (teardown_evidence != nullptr) { ++teardown_evidence->retired; }
#endif
                ++cq_head;
                // Commit each consumed CQE, including when a later CQE is invalid.
                std::atomic_ref(*cq_head_).store(cq_head, std::memory_order_release);
            }
            if (completed == requests.size()) { break; }

            const int result = static_cast<int>(::syscall(SYS_io_uring_enter, ring_fd_.get(), 0U,
                                                          1U, IORING_ENTER_GETEVENTS, nullptr, 0U));
            if (result < 0 && errno != EINTR) { throw_last_error("io_uring_enter wait"); }
        }
        batch_size_ = 0;
    }

    [[nodiscard]] std::int32_t execute_one(const RingRequest& request) {
        std::array<RingRequest, 1> requests{request};
        std::array<std::int32_t, 1> results{};
        execute(requests, results);
        return results[0];
    }

    void fsync(int fd, std::string_view context) {
        const std::int32_t result = execute_one(RingRequest{IORING_OP_FSYNC, fd, 0, nullptr, 0, 0});
        require_result(result, 0, context);
    }

    static void require_result(std::int32_t result, std::uint64_t expected,
                               std::string_view context) {
        if (result < 0) { throw_system_error(context, -result); }
        if (static_cast<std::uint64_t>(result) != expected) {
            throw std::runtime_error(std::string(context) + " completed " +
                                          std::to_string(result) + " of " +
                                          std::to_string(expected) + " bytes");
        }
    }

private:
    [[noreturn]] static void retirement_failed() noexcept {
        // Unwinding would release memory still potentially owned by the kernel.
        std::fputs("fatal: io_uring checkpoint retirement could not be proved\n", stderr);
        std::abort();
    }

    void retire_outstanding() noexcept {
        if (batch_size_ == 0) { return; }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        // This ring has no SQPOLL and a single submitting thread. After enter returns,
        // SQ head identifies exactly the consumed prefix, even on partial/failed submit.
        // Retract the unconsumed suffix before submitting any cancellation.
        const std::uint32_t head = std::atomic_ref(*sq_head_).load(std::memory_order_acquire);
        const unsigned accepted = head - batch_start_;
        if (accepted > batch_size_) { retirement_failed(); }
        outstanding_ &= (1U << accepted) - 1U;
        std::atomic_ref(*sq_tail_).store(head, std::memory_order_release);

        // One cancel per original user_data works without the Linux 5.19 CANCEL_ALL flags.
        // A cancel CQE (including -EALREADY/-ENOENT) is NOT the original operation's CQE.
        std::uint32_t cancellations = outstanding_;
        unsigned cancel_count = 0;
        for (unsigned index = 0; index < accepted; ++index) {
            if ((outstanding_ & (1U << index)) == 0) { continue; }
            const std::uint32_t slot = (head + cancel_count) & *sq_mask_;
            io_uring_sqe& sqe = sqes_[slot];
            std::memset(&sqe, 0, sizeof(sqe));
            sqe.opcode = IORING_OP_ASYNC_CANCEL;
            sqe.fd = -1;
            sqe.addr = (static_cast<std::uint64_t>(next_batch_id_) << 32U) | (index + 1U);
            sqe.user_data = index + 1U; // batch zero is reserved for cancellation CQEs
            sq_array_[(head + cancel_count) & *sq_mask_] = slot;
            ++cancel_count;
        }
        std::atomic_ref(*sq_tail_).store(head + cancel_count, std::memory_order_release);
        unsigned submitted = 0;
        while (submitted < cancel_count) {
            if (std::chrono::steady_clock::now() >= deadline) { retirement_failed(); }
            const int result = static_cast<int>(::syscall(
                SYS_io_uring_enter, ring_fd_.get(), cancel_count - submitted, 0U, 0U, nullptr, 0U));
            if (result < 0) {
                if (errno == EINTR) { continue; }
                retirement_failed();
            }
            if (result == 0 || static_cast<unsigned>(result) > cancel_count - submitted) {
                retirement_failed();
            }
            submitted += static_cast<unsigned>(result);
        }
        while (outstanding_ != 0 || cancellations != 0) {
            if (std::chrono::steady_clock::now() >= deadline) { retirement_failed(); }
            std::uint32_t cq_head = std::atomic_ref(*cq_head_).load(std::memory_order_relaxed);
            const std::uint32_t cq_tail = std::atomic_ref(*cq_tail_).load(std::memory_order_acquire);
            while (cq_head != cq_tail) {
                const io_uring_cqe& cqe = cqes_[cq_head & *cq_mask_];
                const std::uint64_t index = cqe.user_data & 0xffffffffULL;
                const std::uint64_t batch = cqe.user_data >> 32U;
                if (index == 0 || index > accepted ||
                    (batch != 0 && batch != next_batch_id_)) {
                    retirement_failed();
                }
                const std::uint32_t bit = 1U << (index - 1U);
                auto& pending = batch == 0 ? cancellations : outstanding_;
                if ((pending & bit) == 0) { retirement_failed(); }
                if (batch == 0 && cqe.res != 0 && cqe.res != -ENOENT && cqe.res != -EALREADY) {
                    retirement_failed();
                }
                pending &= ~bit;
#if defined(NINFER_IO_URING_TESTING)
                if (batch != 0 && teardown_evidence != nullptr) { ++teardown_evidence->retired; }
#endif
                ++cq_head;
                std::atomic_ref(*cq_head_).store(cq_head, std::memory_order_release);
            }
            if (outstanding_ == 0 && cancellations == 0) { break; }
            // Run pending task_work/overflow flushing without an unbounded GETEVENTS wait.
            const int result = static_cast<int>(::syscall(
                SYS_io_uring_enter, ring_fd_.get(), 0U, 0U, IORING_ENTER_GETEVENTS, nullptr, 0U));
            if (result < 0 && errno != EINTR) { retirement_failed(); }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        batch_size_ = 0;
    }

    void reset() noexcept {
        retire_outstanding();
        ring_fd_.reset();
        if (sqes_map_ != nullptr) { ::munmap(sqes_map_, sqes_bytes_); }
        if (single_mmap_) {
            if (sq_ring_ != nullptr) { ::munmap(sq_ring_, sq_ring_bytes_); }
        } else {
            if (cq_ring_ != nullptr) { ::munmap(cq_ring_, cq_ring_bytes_); }
            if (sq_ring_ != nullptr) { ::munmap(sq_ring_, sq_ring_bytes_); }
        }
        sqes_map_      = nullptr;
        sq_ring_       = nullptr;
        cq_ring_       = nullptr;
        sq_ring_bytes_ = 0;
        cq_ring_bytes_ = 0;
        sqes_bytes_    = 0;
        single_mmap_   = false;
        sq_head_       = nullptr;
        sq_tail_       = nullptr;
        sq_mask_       = nullptr;
        sq_entries_    = nullptr;
        sq_array_      = nullptr;
        sqes_          = nullptr;
        cq_head_       = nullptr;
        cq_tail_       = nullptr;
        cq_mask_       = nullptr;
        cq_entries_    = nullptr;
        cqes_          = nullptr;
        next_batch_id_ = 0;
    }

    UniqueFd ring_fd_;
    void* sq_ring_             = nullptr;
    void* cq_ring_             = nullptr;
    void* sqes_map_            = nullptr;
    std::size_t sq_ring_bytes_ = 0;
    std::size_t cq_ring_bytes_ = 0;
    std::size_t sqes_bytes_    = 0;
    bool single_mmap_          = false;

    std::uint32_t* sq_head_    = nullptr;
    std::uint32_t* sq_tail_    = nullptr;
    std::uint32_t* sq_mask_    = nullptr;
    std::uint32_t* sq_entries_ = nullptr;
    std::uint32_t* sq_array_   = nullptr;
    io_uring_sqe* sqes_        = nullptr;

    std::uint32_t* cq_head_      = nullptr;
    std::uint32_t* cq_tail_      = nullptr;
    std::uint32_t* cq_mask_      = nullptr;
    std::uint32_t* cq_entries_   = nullptr;
    io_uring_cqe* cqes_          = nullptr;
    std::uint32_t next_batch_id_ = 0;
    std::uint32_t batch_start_   = 0;
    unsigned batch_size_        = 0;
    std::uint32_t outstanding_   = 0;
};

class AlignedBuffer {
public:
    AlignedBuffer(std::size_t alignment, std::size_t bytes) : bytes_(bytes) {
        void* allocation = nullptr;
        const int result = ::posix_memalign(&allocation, alignment, bytes);
        if (result != 0) { throw_system_error("allocate aligned direct-I/O buffer", result); }
        data_ = static_cast<std::byte*>(allocation);
    }

    ~AlignedBuffer() { std::free(data_); }

    AlignedBuffer(const AlignedBuffer&)            = delete;
    AlignedBuffer& operator=(const AlignedBuffer&) = delete;

    AlignedBuffer(AlignedBuffer&& other) noexcept
        : data_(std::exchange(other.data_, nullptr)), bytes_(std::exchange(other.bytes_, 0)) {}

    AlignedBuffer& operator=(AlignedBuffer&& other) noexcept {
        if (this != &other) {
            std::free(data_);
            data_  = std::exchange(other.data_, nullptr);
            bytes_ = std::exchange(other.bytes_, 0);
        }
        return *this;
    }

    [[nodiscard]] std::byte* data() noexcept { return data_; }

    [[nodiscard]] std::size_t size() const noexcept { return bytes_; }

private:
    std::byte* data_   = nullptr;
    std::size_t bytes_ = 0;
};

struct DirectIoAlignment {
    std::size_t memory = 0;
    std::size_t offset = 0;
};

[[nodiscard]] std::uint64_t round_up(std::uint64_t value, std::size_t alignment) {
    const std::uint64_t mask = alignment - 1U;
    if (value > std::numeric_limits<std::uint64_t>::max() - mask) {
        throw std::runtime_error("checkpoint direct-I/O length overflows");
    }
    return (value + mask) & ~mask;
}


void require_local_filesystem(int fd) {
    struct statfs info{};
    if (::fstatfs(fd, &info) != 0) throw_last_error("inspect checkpoint filesystem");
    switch (static_cast<unsigned long>(info.f_type)) {
    case 0xef53:     // ext4
    case 0x58465342: // XFS
    case 0x9123683e: // Btrfs
    case 0xf2f52010: // F2FS
    case 0x2fc12fc1: // ZFS
        return;
    default:
        throw_system_error("unsupported checkpoint filesystem", EOPNOTSUPP);
    }
}

void unlink_if_exists(int directory_fd, std::string_view name, int flags = 0) {
    const std::string path(name);
    if (::unlinkat(directory_fd, path.c_str(), flags) != 0 && errno != ENOENT) {
        throw_last_error("remove checkpoint staging path");
    }
}

DirectIoAlignment verify_storage_capabilities(int root_fd, NativeIoUring& ring) {
    static std::atomic<std::uint64_t> sequence{0};
    const std::string nonce = std::to_string(static_cast<unsigned long long>(::getpid())) + "-" +
                              std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    const std::string direct_name = ".io-uring-probe-" + nonce + "-a";
    const std::string other_name  = ".io-uring-probe-" + nonce + "-b";

    UniqueFd direct;
    UniqueFd other;
    bool direct_exists = false;
    bool other_exists  = false;
    auto cleanup       = [&]() noexcept {
        direct.reset();
        other.reset();
        if (direct_exists) { ::unlinkat(root_fd, direct_name.c_str(), 0); }
        if (other_exists) { ::unlinkat(root_fd, other_name.c_str(), 0); }
        try {
            ring.fsync(root_fd, "fsync checkpoint root after capability probe cleanup");
        } catch (...) {}
    };

    try {
        const int direct_fd =
            ::openat(root_fd, direct_name.c_str(),
                     O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT, 0600);
        if (direct_fd < 0) { throw_last_error("open O_DIRECT checkpoint capability probe"); }
        direct.reset(direct_fd);
        direct_exists = true;

        struct statx status{};
        bool reported = false;
        {
            const int result =
                ::syscall(SYS_statx, direct.get(), "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC,
                          STATX_DIOALIGN, &status);
            if (result != 0 && errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
                throw_last_error("statx checkpoint direct-I/O alignment");
            }
            reported = result == 0 && (status.stx_mask & STATX_DIOALIGN) != 0;
        }
        // ZFS and older WSL kernels can support O_DIRECT without reporting DIOALIGN.
        // Use the conservative read unit, then prove it with the real write/read/fsync
        // probe below. Payload I/O still uses O_DIRECT and the raw syscall ring.
        DirectIoAlignment alignment{reported ? status.stx_dio_mem_align : 4096U,
                                    reported ? status.stx_dio_offset_align : 4096U};
        if (!std::has_single_bit(alignment.memory) || !std::has_single_bit(alignment.offset) ||
            alignment.memory > kMaximumDioAlignment || alignment.offset > kMaximumDioAlignment) {
            throw std::runtime_error(
                "checkpoint filesystem reported unsupported O_DIRECT alignment");
        }
        const std::size_t allocation_alignment =
            std::max(alignment.memory, static_cast<std::size_t>(alignof(std::max_align_t)));
        const std::size_t io_bytes =
            std::max<std::size_t>(4096U, std::max(alignment.memory, alignment.offset));
        if (io_bytes > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error(
                "checkpoint direct-I/O alignment exceeds io_uring limits");
        }
        const std::size_t logical_bytes = io_bytes - 1U;
        AlignedBuffer buffer(allocation_alignment, io_bytes);
        for (std::size_t index = 0; index < logical_bytes; ++index) {
            buffer.data()[index] = static_cast<std::byte>((index * 131U + 17U) & 0xffU);
        }
        buffer.data()[logical_bytes] = std::byte{0};

        std::int32_t result =
            ring.execute_one(RingRequest{IORING_OP_WRITE, direct.get(), 0, buffer.data(),
                                         static_cast<std::uint32_t>(io_bytes), 0});
        NativeIoUring::require_result(result, io_bytes, "io_uring O_DIRECT capability write");
        if (::ftruncate(direct.get(), static_cast<off_t>(logical_bytes)) != 0) {
            throw_last_error("truncate checkpoint capability probe to logical length");
        }
        ring.fsync(direct.get(), "io_uring fsync checkpoint capability probe");
        ring.fsync(root_fd, "io_uring fsync checkpoint root capability probe");

        std::memset(buffer.data(), 0, buffer.size());
        result = ring.execute_one(RingRequest{IORING_OP_READ, direct.get(), 0, buffer.data(),
                                              static_cast<std::uint32_t>(io_bytes), 0});
        NativeIoUring::require_result(result, logical_bytes,
                                      "io_uring O_DIRECT logical-length capability read");
        for (std::size_t index = 0; index < logical_bytes; ++index) {
            const std::byte expected = static_cast<std::byte>((index * 131U + 17U) & 0xffU);
            if (buffer.data()[index] != expected) {
                throw std::runtime_error("checkpoint O_DIRECT capability probe was corrupted");
            }
        }

        const int other_fd = ::openat(root_fd, other_name.c_str(),
                                      O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (other_fd < 0) { throw_last_error("create checkpoint rename capability probe"); }
        other.reset(other_fd);
        other_exists = true;
        std::byte marker{0x5a};
        result = ring.execute_one(RingRequest{IORING_OP_WRITE, other.get(), 0, &marker, 1, 0});
        NativeIoUring::require_result(result, 1, "io_uring checkpoint manifest capability write");
        ring.fsync(other.get(), "io_uring fsync checkpoint manifest capability probe");
        ring.fsync(root_fd, "io_uring fsync checkpoint rename capability entries");
        if (::renameat(root_fd, other_name.c_str(), root_fd, direct_name.c_str()) != 0)
            throw_last_error("replace checkpoint capability probe");
        other_exists = false;
        if (::renameat2(root_fd, direct_name.c_str(), root_fd, other_name.c_str(), RENAME_NOREPLACE) != 0)
            throw_last_error("publish checkpoint capability probe");
        direct_exists = false;
        other_exists = true;
        ring.fsync(root_fd, "io_uring fsync checkpoint publication capability probe");

        direct.reset();
        other.reset();
        unlink_if_exists(root_fd, other_name);
        other_exists = false;
        ring.fsync(root_fd, "io_uring fsync checkpoint capability probe cleanup");
        return alignment;
    } catch (...) {
        cleanup();
        throw;
    }
}
std::vector<AlignedBuffer> make_batch_buffers(std::size_t count, DirectIoAlignment alignment,
                                              std::size_t bytes) {
    std::vector<AlignedBuffer> buffers;
    buffers.reserve(count);
    const std::size_t allocation_alignment =
        std::max(alignment.memory, static_cast<std::size_t>(alignof(std::max_align_t)));
    for (std::size_t index = 0; index < count; ++index) {
        buffers.emplace_back(allocation_alignment, bytes);
    }
    return buffers;
}

class PendingCheckpointRead final : public ContinuationCheckpointReadCompletion {
public:
    PendingCheckpointRead(UniqueFd file, std::uint64_t file_bytes,
                          std::span<const ContinuationCheckpointReadRequest> requests)
        : file_(std::move(file)), file_bytes_(file_bytes),
          requests_(requests.begin(), requests.end()) {}

    void wait() override {
        std::unique_lock lock(mutex_);
        done_.wait(lock, [&] { return finished_; });
        if (error_) { std::rethrow_exception(error_); }
    }

    [[nodiscard]] int fd() const noexcept { return file_.get(); }
    [[nodiscard]] std::uint64_t file_bytes() const noexcept { return file_bytes_; }
    [[nodiscard]] std::span<const ContinuationCheckpointReadRequest> requests() const noexcept {
        return requests_;
    }

    void finish(std::exception_ptr error) noexcept {
        {
            std::lock_guard lock(mutex_);
            error_    = std::move(error);
            finished_ = true;
        }
        done_.notify_all();
    }

private:
    UniqueFd file_;
    std::uint64_t file_bytes_ = 0;
    std::vector<ContinuationCheckpointReadRequest> requests_;
    std::mutex mutex_;
    std::condition_variable done_;
    bool finished_ = false;
    std::exception_ptr error_;
};

// O_DIRECT reads of published payloads, executed on one worker thread that owns the ring.
// Each batch is issued kIoQueueDepth chunks at a time, so a 32 MiB request keeps eight 4 MiB
// reads in flight instead of one; submit() only validates and queues, and the returned
// completion lets the caller pipeline verification against the reads still on the device.
class IoUringContinuationReadQueue final : public ContinuationCheckpointReadQueue {
public:
#if defined(NINFER_IO_URING_TESTING)
    IoUringContinuationReadQueue(const io::DurableDirectory& root, TestRead read)
        : device_(root.status().st_dev), test_read_(std::move(read)),
          worker_([this] { serve(); }) {}
#endif
    explicit IoUringContinuationReadQueue(const io::DurableDirectory& root)
        : device_(root.status().st_dev) {
        ring_.initialize();
        require_local_filesystem(root.fd());
        alignment_ = verify_storage_capabilities(root.fd(), ring_);
        const std::size_t buffer_bytes = static_cast<std::size_t>(
            round_up(kDirectChunkBytes + alignment_.offset, alignment_.offset));
        buffers_ = make_batch_buffers(kIoQueueDepth, alignment_, buffer_bytes);
        worker_  = std::thread([this] { serve(); });
    }

    ~IoUringContinuationReadQueue() override {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        pending_.notify_all();
        if (worker_.joinable()) { worker_.join(); }
    }

    [[nodiscard]] bool available() const noexcept override {
        return !failed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::string_view backend_name() const noexcept override {
        return "io_uring-odirect";
    }

    [[nodiscard]] std::unique_ptr<ContinuationCheckpointReadCompletion>
    submit(int borrowed_fd, std::span<const ContinuationCheckpointReadRequest> requests) override {
        UniqueFd file(::fcntl(borrowed_fd, F_DUPFD_CLOEXEC, 0));
        if (!file) throw_last_error("pin checkpoint read file");
        const auto flags = ::fcntl(file.get(), F_GETFL);
        if (flags < 0 || ::fcntl(file.get(), F_SETFL, flags | O_DIRECT) != 0)
            throw_last_error("enable direct checkpoint payload reads");
        struct stat status{};
        if (::fstat(file.get(), &status) != 0) throw_last_error("stat checkpoint read file");
        if (!S_ISREG(status.st_mode) || status.st_size < 0 || status.st_dev != device_)
            throw_system_error("unsupported checkpoint read file", EINVAL);
        const auto file_bytes = static_cast<std::uint64_t>(status.st_size);
        validate_checkpoint_reads(file_bytes, requests);
        auto completion = std::make_shared<PendingCheckpointRead>(std::move(file), file_bytes,
                                                                  requests);
        // Allocate the caller's handle before publishing borrowed destinations to the worker.
        struct Handle final : ContinuationCheckpointReadCompletion {
            explicit Handle(std::shared_ptr<PendingCheckpointRead> shared)
                : shared_(std::move(shared)) {}
            ~Handle() override {
                if (accepted_) { try { wait(); } catch (...) {} }
            }
            void wait() override { shared_->wait(); }
            bool accepted_ = false;
            std::shared_ptr<PendingCheckpointRead> shared_;
        };
#if defined(NINFER_IO_URING_TESTING)
        if (fail_next_handle_allocation.exchange(false, std::memory_order_acq_rel)) {
            throw std::bad_alloc();
        }
#endif
        auto handle = std::make_unique<Handle>(completion);
        {
            std::lock_guard lock(mutex_);
            ensure_accepting();
            if (queue_.size() >= kIoQueueDepth * 2)
                throw_system_error("checkpoint read queue is full", EAGAIN);
            queue_.push_back(std::move(completion));
            handle->accepted_ = true;
        }
        pending_.notify_one();
        return handle;
    }

private:
    void ensure_accepting() const {
        if (failure_) { std::rethrow_exception(failure_); }
        if (stopping_) {
            throw std::runtime_error("io_uring checkpoint read queue is stopping");
        }
    }

    struct Chunk {
        std::size_t request = 0;
        std::size_t copied  = 0;
        std::size_t prefix  = 0;
        std::size_t logical = 0;
        std::size_t submitted = 0;
    };

    void serve() noexcept {
        for (;;) {
            std::shared_ptr<PendingCheckpointRead> job;
            std::exception_ptr error;
            {
                std::unique_lock lock(mutex_);
                pending_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) { return; }
                job = std::move(queue_.front());
                queue_.pop_front();
                error = failure_;
            }
            if (!error) {
                try {
                    execute(*job);
                } catch (...) {
                    error = std::current_exception();
                    if (!ring_.available()) {
                        std::lock_guard lock(mutex_);
                        failure_ = error;
                        failed_.store(true, std::memory_order_release);
                    }
                }
            }
            job->finish(std::move(error));
        }
    }

    // Every request is split into aligned chunks of at most kDirectChunkBytes and issued to the
    // ring kIoQueueDepth at a time; each landed chunk is copied from its bounce buffer into the
    // caller's destination before the next batch is issued.
    void execute(PendingCheckpointRead& job) {
#if defined(NINFER_IO_URING_TESTING)
        if (test_read_) return test_read_(job.fd(), job.requests());
#endif
        const std::span<const ContinuationCheckpointReadRequest> requests = job.requests();
        std::array<RingRequest, kIoQueueDepth> ring_requests{};
        std::array<Chunk, kIoQueueDepth> chunks{};
        std::array<std::int32_t, kIoQueueDepth> results{};
        std::size_t request = 0;
        std::size_t copied  = 0;
        while (request < requests.size()) {
            std::size_t count = 0;
            while (count < kIoQueueDepth && request < requests.size()) {
                const ContinuationCheckpointReadRequest& current = requests[request];
                const std::uint64_t offset                       = current.file_offset + copied;
                const std::uint64_t aligned_offset =
                    offset & ~(static_cast<std::uint64_t>(alignment_.offset) - 1U);
                const std::size_t prefix  = static_cast<std::size_t>(offset - aligned_offset);
                const std::size_t logical = std::min(
                    current.destination.size() - copied,
                    std::min(kDirectChunkBytes, buffers_[count].size() - prefix));
                const std::size_t required  = prefix + logical;
                const std::size_t submitted =
                    static_cast<std::size_t>(round_up(required, alignment_.offset));
                if (submitted > buffers_[count].size() ||
                    submitted > std::numeric_limits<std::uint32_t>::max()) {
                    throw std::runtime_error("io_uring checkpoint read chunk is invalid");
                }
                chunks[count] = Chunk{.request   = request,
                                      .copied    = copied,
                                      .prefix    = prefix,
                                      .logical   = logical,
                                      .submitted = submitted};
                ring_requests[count] =
                    RingRequest{IORING_OP_READ, job.fd(), aligned_offset, buffers_[count].data(),
                                static_cast<std::uint32_t>(submitted), 0};
                ++count;
                copied += logical;
                if (copied == current.destination.size()) {
                    ++request;
                    copied = 0;
                }
            }
            ring_.execute(std::span(ring_requests).first(count), std::span(results).first(count));
            for (std::size_t index = 0; index < count; ++index) {
                const Chunk& chunk = chunks[index];
                if (results[index] < 0) {
                    throw_system_error("io_uring checkpoint payload read", -results[index]);
                }
                if (static_cast<std::size_t>(results[index]) < chunk.prefix + chunk.logical) {
                    throw std::runtime_error("io_uring checkpoint payload read was short");
                }
                std::memcpy(requests[chunk.request].destination.data() + chunk.copied,
                            buffers_[index].data() + chunk.prefix, chunk.logical);
            }
        }
    }

    const dev_t device_;
    NativeIoUring ring_;
    DirectIoAlignment alignment_;
    std::vector<AlignedBuffer> buffers_;
    std::mutex mutex_;
    std::condition_variable pending_;
    std::deque<std::shared_ptr<PendingCheckpointRead>> queue_;
    std::exception_ptr failure_;
    std::atomic<bool> failed_{false};
    bool stopping_ = false;
#if defined(NINFER_IO_URING_TESTING)
    TestRead test_read_;
#endif
    std::thread worker_;
};

} // namespace

IoUringCheckpointCapability probe_io_uring_checkpoint_capability(const io::DurableDirectory& root) noexcept {
    try {
        NativeIoUring ring;
        ring.initialize();
        require_local_filesystem(root.fd());
        const auto alignment = verify_storage_capabilities(root.fd(), ring);
        return {alignment.memory, alignment.offset, {}};
    } catch (const std::system_error& error) {
        return {0, 0, error.code()};
    } catch (...) {
        return {0, 0, std::make_error_code(std::errc::io_error)};
    }
}

std::shared_ptr<ContinuationCheckpointReadQueue>
make_io_uring_checkpoint_read_queue(const io::DurableDirectory& root) {
    return std::make_shared<IoUringContinuationReadQueue>(root);
}

#if defined(NINFER_IO_URING_TESTING)
std::shared_ptr<ContinuationCheckpointReadQueue>
io_uring_checkpoint_test_queue(const io::DurableDirectory& root, TestRead read) {
    return std::make_shared<IoUringContinuationReadQueue>(root, std::move(read));
}

void io_uring_checkpoint_test_fail_next_submitted_batch() noexcept {
    fail_next_submitted_batch.store(true, std::memory_order_release);
}

void io_uring_checkpoint_test_fail_next_handle_allocation() noexcept {
    fail_next_handle_allocation.store(true, std::memory_order_release);
}

IoUringCheckpointTeardownEvidence
io_uring_checkpoint_test_delayed_teardown(int borrowed_fd) {
    NativeIoUring ring;
    ring.initialize();
    std::array<std::byte, 4096> buffer{};
    __kernel_timespec delay{0, 250'000'000};
    const std::array requests{
        RingRequest{IORING_OP_TIMEOUT, -1, 0, &delay, 1, 0},
        RingRequest{IORING_OP_READ, borrowed_fd, 0, buffer.data(), buffer.size(), 0},
    };
    std::array<std::int32_t, 2> results{};
    IoUringCheckpointTeardownEvidence evidence;
    teardown_evidence = &evidence;
    try {
        ring.execute(requests, results);
    } catch (const std::system_error& error) {
        teardown_evidence = nullptr;
        if (error.code() != std::errc::io_error) { throw; }
    } catch (...) {
        teardown_evidence = nullptr;
        throw;
    }
    teardown_evidence = nullptr;
    // Reuse the destination after failure, but keep the allocation mapped so a late
    // kernel write is observable without depending on a userspace sanitizer.
    buffer.fill(std::byte{0x37});
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    evidence.poisoned_buffer_unchanged =
        std::all_of(buffer.begin(), buffer.end(),
                    [](std::byte value) { return value == std::byte{0x37}; });
    return evidence;
}

#endif

} // namespace ninfer::runtime
