// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <utility>

namespace synosdk {
namespace detail {

/// Bounded multi-producer queue with drop-oldest overflow, an overflow
/// counter, and a "latest value" slot that is independent of the queue.
///
/// - `push` never blocks: when the queue is full the oldest element is
///   discarded and `dropped()` grows by one.
/// - `pop` waits up to a timeout. After `close`, queued elements can still be
///   popped; once drained, `pop` returns false, or rethrows the error given
///   to `close`.
/// - `latest` always holds the value set by the most recent `set_latest`,
///   whether or not anything was popped or dropped.
template <typename T, typename Latest = T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity == 0 ? 1 : capacity) {}

    std::size_t capacity() const noexcept { return capacity_; }

    /// Returns false when the queue is closed (the value is discarded and not
    /// counted as an overflow).
    bool push(T value) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_) {
                return false;
            }
            if (queue_.size() >= capacity_) {
                queue_.pop_front();
                ++dropped_;
            }
            queue_.push_back(std::move(value));
        }
        cv_.notify_one();
        return true;
    }

    template <typename Rep, typename Period>
    bool pop(T& out, std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, timeout, [this] { return !queue_.empty() || closed_; });
        if (!queue_.empty()) {
            out = std::move(queue_.front());
            queue_.pop_front();
            return true;
        }
        if (closed_ && error_) {
            std::rethrow_exception(error_);
        }
        return false;
    }

    void set_latest(Latest value) {
        std::lock_guard<std::mutex> lock(mutex_);
        latest_ = std::move(value);
    }

    std::optional<Latest> latest() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return latest_;
    }

    /// Stop accepting values. The first call wins; `error`, when set, is what
    /// `pop` throws once the queue is drained.
    void close(std::exception_ptr error = nullptr) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_) {
                return;
            }
            closed_ = true;
            error_ = std::move(error);
        }
        cv_.notify_all();
    }

    bool closed() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return closed_;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<T> queue_;
    std::optional<Latest> latest_;
    std::uint64_t dropped_ = 0;
    bool closed_ = false;
    std::exception_ptr error_;
};

}  // namespace detail
}  // namespace synosdk
