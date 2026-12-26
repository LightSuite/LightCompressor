// SPDX-License-Identifier: MIT
// Minimal fixed-size thread pool (header-only) for chunk-parallel work.
// One pool job = one independent chunk; codec state stays worker-local.
#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace lc::platform {

class ThreadPool {
public:
    explicit ThreadPool(unsigned workers) {
        if (workers == 0) workers = 1;
        for (unsigned i = 0; i < workers; ++i) {
            threads_.emplace_back([this]() { worker_loop(); });
        }
    }
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_) {
            if (t.joinable()) t.join();
        }
    }

    void submit(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            queue_.push(std::move(job));
        }
        cv_.notify_one();
    }

    void wait_idle() {
        std::unique_lock<std::mutex> lk(mutex_);
        idle_cv_.wait(lk, [this]() { return queue_.empty() && active_ == 0; });
    }

    unsigned workers() const { return static_cast<unsigned>(threads_.size()); }

private:
    void worker_loop() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(mutex_);
                cv_.wait(lk, [this]() { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) return;
                job = std::move(queue_.front());
                queue_.pop();
                ++active_;
            }
            job();
            {
                std::lock_guard<std::mutex> lk(mutex_);
                --active_;
            }
            idle_cv_.notify_all();
        }
    }

    std::vector<std::thread> threads_;
    std::queue<std::function<void()>> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    bool stop_ = false;
    unsigned active_ = 0;
};

}  // namespace lc::platform
