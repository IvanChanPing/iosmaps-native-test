#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace iosmaps {

// Purpose: one bounded CPU-only final-copy worker for persistent geometry leases.
// Invocation: GeometryPool reserves/maps on GL, then submits immutable source bytes.
// Contract: no GL/JNI/renderer access on this thread. Release/acquire publishes the
// completed memcpy; shared source ownership prevents eviction freeing its input.
// Capacity includes queued and running copies; rejection leaves coverage pending.
// stop joins before any mapping/context is destroyed, without a UI or GL dependency.
// Verification: persistent host parity, pending cancellation and teardown tests.
class GeometryWriter {
public:
#ifdef IOSMAPS_GEOMETRY_WRITER_TEST
    // Host-only deterministic gate: absent from Android, never a runtime setting.
    static inline std::function<void()> beforeCopy;
#endif
    struct Task {
        std::shared_ptr<const std::vector<std::uint8_t>> source;
        void* destination;
        std::atomic<bool> done{false};
        std::uint64_t nanos = 0;
        Task(std::shared_ptr<const std::vector<std::uint8_t>> bytes, void* pointer)
            : source(std::move(bytes)), destination(pointer) {}
    };
    ~GeometryWriter() { stop(); }
    void setWake(std::function<bool()> wake) { wake_ = std::move(wake); }
    std::atomic<std::uint64_t> wakeErrors{0};
    std::shared_ptr<Task> submit(std::shared_ptr<const std::vector<std::uint8_t>> source, void* destination) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || count_ >= 32 || source->size() > (192U << 20) - bytes_) return {};
        auto task = std::make_shared<Task>(std::move(source), destination);
        if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
        queue_.push_back(task); ++count_; bytes_ += task->source->size();
        condition_.notify_one(); return task;
    }
    // Correctness probes only: normal callbacks inspect Task::done without waiting.
    bool wait(const std::shared_ptr<Task>& task) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, std::chrono::seconds(1), [&] { return task->done.load(std::memory_order_acquire); });
    }
    void stop() {
        { std::lock_guard<std::mutex> lock(mutex_); stopping_ = true; }
        condition_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
private:
    void run() {
        for (;;) {
            std::shared_ptr<Task> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;
                task = queue_.front(); queue_.pop_front();
            }
            const auto start = std::chrono::steady_clock::now();
#ifdef IOSMAPS_GEOMETRY_WRITER_TEST
            if (beforeCopy) beforeCopy();
#endif
            std::memcpy(task->destination, task->source->data(), task->source->size());
            task->nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                --count_; bytes_ -= task->source->size();
                task->done.store(true, std::memory_order_release);
            }
            condition_.notify_all();
            if (wake_ && !wake_()) ++wakeErrors; // configured before submission; never owns a UI/GL lock
        }
    }
    std::mutex mutex_;
    std::condition_variable condition_;
    std::thread thread_;
    std::deque<std::shared_ptr<Task>> queue_;
    std::size_t count_ = 0, bytes_ = 0;
    bool stopping_ = false;
    std::function<bool()> wake_;
};
} // namespace iosmaps
