#pragma once

#include "runtime/engine/checkpoint_control.h"

namespace ninfer::runtime {

// A preparation owns one admission credit until enqueue transfers it to the consumer.
// Both counters are protected by the engine queue mutex.
class SubmissionCapacity {
public:
    bool preparing() const noexcept { return preparing_ != 0; }
    void release() noexcept { --outstanding_; }

    template<class Closed, class Measuring, class Identify, class Prepare, class Enqueue>
    void submit(std::mutex& mutex, std::condition_variable& wake, std::size_t limit,
                CheckpointGate* gate, std::chrono::steady_clock::time_point deadline,
                std::stop_token stop, Closed closed, Measuring measuring, Identify identify,
                Prepare prepare, Enqueue enqueue) {
        const auto check = [&] {
            if (closed())
                throw RequestError(RequestErrorKind::Unavailable, "inference engine is unavailable");
            if (std::chrono::steady_clock::now() >= deadline)
                throw RequestError(RequestErrorKind::QueueTimeout, "inference request expired before enqueue");
        };
        // Do not charge global capacity behind an already running pointer replacement.
        if (gate) (void)gate->lock_for_submission(deadline, stop);
        {
            std::unique_lock lock(mutex);
            wake.wait_until(lock, deadline, [&] { return closed() || !measuring(); });
            check();
            if (outstanding_ >= limit)
                throw RequestError(RequestErrorKind::Overloaded, "inference request queue is full");
            identify();
            ++outstanding_;
            ++preparing_;
        }
        try {
            prepare();
            // A replacement can also start while grammar preparation owns its credit.
            auto gate_lock = gate ? gate->lock_for_submission(deadline, stop) : std::unique_lock<std::mutex>{};
            std::lock_guard lock(mutex);
            check();
            enqueue();
            if (gate) {
                ++gate->active;
                gate->advance();
            }
            --preparing_;
        } catch (...) {
            {
                std::lock_guard lock(mutex);
                --preparing_;
                release();
            }
            wake.notify_all();
            throw;
        }
    }
private:
    std::size_t outstanding_ = 0, preparing_ = 0;
};

} // namespace ninfer::runtime
