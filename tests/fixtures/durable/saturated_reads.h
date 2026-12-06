#pragma once

#include "fixtures/durable/store_test.h"

#include <fcntl.h>
#include <semaphore>

namespace ninfer::runtime {
std::shared_ptr<ContinuationCheckpointReadQueue> io_uring_checkpoint_test_queue(
    const io::DurableDirectory&, std::function<void(int, std::span<const ContinuationCheckpointReadRequest>)>);
}

namespace durable_test {

// Production admission, fd pinning and queue bounds; only the device dispatch
// is substituted. Hold its first operation and fill every pending read slot.
class SaturatedReads {
    ninfer::io::DurableDirectory root_;
    std::atomic<bool> hold_{false};
    std::binary_semaphore entered_{0}, resume_{0};
    std::array<std::byte, 17> bytes_{};
    std::vector<std::unique_ptr<rt::ContinuationCheckpointReadCompletion>> jobs_;
public:
    const std::shared_ptr<rt::ContinuationCheckpointReadQueue> queue;
    explicit SaturatedReads(const std::filesystem::path& root)
        : root_(ninfer::io::DurableDirectory::open_root(root, true)),
          queue(rt::io_uring_checkpoint_test_queue(root_, [this](int fd, auto requests) {
              if (hold_.exchange(false)) {
                  entered_.release();
                  resume_.acquire();
              }
              auto file = ::open(("/proc/self/fd/" + std::to_string(fd)).c_str(), O_RDONLY | O_CLOEXEC);
              check(file >= 0, "could not reopen queue file");
              auto completion = FileReadQueue{}.submit(file, requests);
              ::close(file);
              completion->wait();
          })) {}
    void fill() {
        root_.create_file("queue-probe").write_exact(bytes("x"));
        auto file = root_.open_read("queue-probe");
        auto submit = [&](std::byte& value) {
            const rt::ContinuationCheckpointReadRequest request{0, {&value, 1}};
            return queue->submit(file.fd(), {&request, 1});
        };
        hold_ = true;
        jobs_.push_back(submit(bytes_[0]));
        check(entered_.try_acquire_for(std::chrono::seconds(2)), "worker did not accept first read");
        for (unsigned i = 1; i < bytes_.size(); ++i) jobs_.push_back(submit(bytes_[i]));
        std::byte extra;
        try { auto unexpected = submit(extra); resume_.release(); unexpected->wait(); }
        catch (const std::system_error& e) {
            if (e.code() == std::errc::resource_unavailable_try_again) return;
            throw;
        }
        throw std::runtime_error("reader queue did not report EAGAIN");
    }
    void drain() {
        if (jobs_.empty()) return;
        resume_.release();
        for (const auto& job : jobs_) job->wait();
        jobs_.clear();
        check(std::ranges::all_of(bytes_, [](auto b) { return b == std::byte{'x'}; }), "queue lost a read");
    }
    ~SaturatedReads() { drain(); }
};

} // namespace durable_test
