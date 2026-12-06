#pragma once

#include "ninfer/types.h"
#include "runtime/contract/durable_engine_api.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <map>
#include <mutex>
#include <stop_token>

namespace ninfer::runtime {

inline bool session_digest(std::string_view value) noexcept {
    return value.size() == 64 && std::ranges::all_of(value, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

// Strong references belong to submissions, tokens and native owners, not the registry.
struct CheckpointGate {
    explicit CheckpointGate(std::string_view key) : digest(key) {}
    const std::string digest;
    std::mutex mutex;
    // Only callers may block on the current-pointer sync. Worker retirements that overlap
    // an already accepted publication linearize immediately after it, not inside its fsync.
    std::mutex publication;
    std::condition_variable_any published;
    bool replacing = false;
    std::uint64_t after_replace = 0;
    std::uint64_t epoch = 0, order = 0;
    std::size_t active = 0;
    std::string tag;
    void advance() noexcept { ++(replacing ? after_replace : epoch); }
    std::uint64_t observed() const noexcept { return epoch + after_replace; }

    // The returned short lock orders ingress with the epoch check at the start of publish.
    // Never acquire the publication mutex on ingress: it spans blocking storage I/O.
    auto lock_for_submission(std::chrono::steady_clock::time_point deadline, std::stop_token stop) {
        std::unique_lock lock(mutex);
        if (replacing) published.wait_until(lock, stop, deadline, [&] { return !replacing; });
        if (stop.stop_requested())
            throw RequestError(RequestErrorKind::Unavailable, "inference engine is unavailable");
        if (std::chrono::steady_clock::now() >= deadline)
            throw RequestError(RequestErrorKind::QueueTimeout,
                               "inference request expired at checkpoint publication");
        return lock;
    }
};

class CheckpointSessions {
public:
    std::shared_ptr<CheckpointGate> find(std::string_view digest) {
        std::lock_guard lock(mutex_);
        const auto i = gates_.find(digest);
        return i == gates_.end() ? nullptr : i->second.lock();
    }

    std::shared_ptr<CheckpointGate> get(std::string_view digest) {
        if (!session_digest(digest)) throw std::invalid_argument("invalid session digest");
        std::lock_guard lock(mutex_);
        if (const auto i = gates_.find(digest); i != gates_.end())
            if (auto gate = i->second.lock()) return gate;
        if (gates_.size() >= sweep_at_) {
            std::erase_if(gates_, [](const auto& entry) { return entry.second.expired(); });
            sweep_at_ = std::max<std::size_t>(64, 2 * gates_.size());
        }
        auto gate = std::make_shared<CheckpointGate>(digest);
        gates_.insert_or_assign(gate->digest, gate);
        return gate;
    }

    DurableSessionEpoch epoch(std::string_view digest) {
        auto gate = get(digest);
        std::lock_guard lock(gate->mutex);
        return {gate->observed(), gate};
    }

    DurablePublicationResult publish(std::string_view digest, std::string_view tag,
                                     const DurableSessionEpoch& expected,
                                     const std::function<bool()>& replace_sync) {
        if (tag.empty()) return {DurableExportState::Refused, DurableReason::EmptyTag};
        auto gate = get(digest);
        std::lock_guard publish(gate->publication);
        {
            std::lock_guard lock(gate->mutex);
            if (gate != expected.gate || gate->epoch != expected.value || gate->tag != tag)
                return {DurableExportState::Stale, DurableReason::StalePublication};
            gate->replacing = true;
        }
        bool replaced = false;
        try { replaced = replace_sync(); } catch (...) {}
        {
            std::lock_guard lock(gate->mutex);
            gate->epoch += std::exchange(gate->after_replace, 0);
            gate->replacing = false;
        }
        gate->published.notify_all();
        if (replaced) return {DurableExportState::Exported, DurableReason::None};
        return {DurableExportState::Refused, DurableReason::IoUnavailable};
    }

private:
    std::mutex mutex_;
    std::map<std::string, std::weak_ptr<CheckpointGate>, std::less<>> gates_;
    std::size_t sweep_at_ = 64;
};

class CheckpointBorrows {
public:
    struct Pin {
        void* object = nullptr;
        void (*cancel)(void*) noexcept = nullptr;
        Pin* next = nullptr;
    };
    template<class T>
    void add(Pin& pin, T& operation) noexcept {
        pin = {&operation, [](void* p) noexcept { static_cast<T*>(p)->cancel(); }, head_};
        head_ = &pin;
    }
    void remove(Pin& pin) noexcept {
        for (auto** p = &head_; *p; p = &(*p)->next)
            if (*p == &pin) { *p = pin.next; return; }
        std::terminate();
    }
    void cancel() noexcept { for (auto* p = head_; p; p = p->next) p->cancel(p->object); }
    bool empty() const noexcept { return !head_; }
private:
    Pin* head_ = nullptr;
};

// Intrusive commands live on the calling thread until completion. In particular the return
// path for a borrowed native operation needs neither a queue allocation nor a free FIFO slot.
class CheckpointCommands {
public:
    struct Command {
        virtual void run() noexcept = 0;
        Command* next = nullptr;
        bool done = false;
        bool retire = false;
        bool accepted = false;
    };
    void push(Command& node) noexcept {
        *tail_ = &node;
        tail_ = &node.next;
    }
    Command* pop() noexcept {
        auto* result = head_;
        if (result) {
            head_ = std::exchange(result->next, nullptr);
            if (!head_) tail_ = &head_;
        }
        return result;
    }
    bool empty() const noexcept { return !head_; }
private:
    Command* head_ = nullptr;
    Command** tail_ = &head_;
};

class CheckpointMailbox {
public:
    enum class Kind { Control, Prepare };
    bool pending() const noexcept { return prepares_.load() || controls_.load(); }
    template<class F, class Closed>
    bool call(std::mutex& mutex, std::condition_variable& wake, std::size_t capacity,
              Closed closed, Kind kind, F&& action) {
        struct Node final : CheckpointCommands::Command {
            explicit Node(F& f) : action(f) {}
            F& action;
            std::exception_ptr error;
            void run() noexcept override { try { action(); } catch (...) { error = std::current_exception(); } }
        } node(action);
        std::unique_lock lock(mutex);
        if (closed()) return false;
        if (kind == Kind::Prepare) {
            if (prepares_ >= capacity) return false;
            ++prepares_;
            prepare_.push(node);
        } else {
            ++controls_;
            control_.push(node);
        }
        wake.notify_all();
        completed_.wait(lock, [&] { return node.done; });
        if (node.error) std::rethrow_exception(node.error);
        return node.accepted;
    }
    // The node was constructed before the native lease. Its unbounded return path remains
    // available during shutdown and cannot allocate or compete for a prepare slot.
    void retire(std::mutex& mutex, std::condition_variable& wake, CheckpointCommands::Command& node) noexcept {
        std::unique_lock lock(mutex);
        node.retire = true;
        ++controls_;
        control_.push(node);
        wake.notify_all();
        completed_.wait(lock, [&] { return node.done; });
    }
    template<class Closed, class Ready, class Started>
    bool boundary(std::mutex& mutex, Closed closed, Ready ready, Started started) {
        if (!pending()) return false;
        std::unique_lock lock(mutex);
        // A stream of HTTP notifications cannot overtake a held prepare indefinitely.
        for (auto n = controls_.load(); n; --n) {
            --controls_;
            auto* node = control_.pop();
            finish(lock, *node, node->retire || !closed());
        }
        if (prepare_.empty()) return false;
        const bool accept = !closed();
        if (accept && !ready()) return true;
        --prepares_;
        finish(lock, *prepare_.pop(), accept);
        // A refused borrow may conflict with an issued native compute grant. Give that
        // grant its turn even if another caller already queued the same save.
        return accept && started();
    }
    template<class Borrowed>
    void drain(std::mutex& mutex, std::condition_variable& wake, Borrowed borrowed) {
        std::unique_lock lock(mutex);
        while (auto* node = prepare_.pop()) {
            --prepares_;
            finish(lock, *node, false);
        }
        while (borrowed() || !control_.empty()) {
            if (auto* node = control_.pop()) {
                --controls_;
                finish(lock, *node, node->retire);
            } else wake.wait(lock);
        }
    }
private:
    void finish(std::unique_lock<std::mutex>& lock, CheckpointCommands::Command& node, bool accept) {
        node.accepted = accept;
        if (accept) {
            lock.unlock();
            node.run();
            lock.lock();
        }
        node.done = true;
        completed_.notify_all();
    }
    std::condition_variable completed_;
    CheckpointCommands control_, prepare_;
    std::atomic<std::size_t> prepares_{0}, controls_{0};
};

} // namespace ninfer::runtime
