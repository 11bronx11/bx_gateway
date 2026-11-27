#pragma once
#include "fiber_sync.h"
#include <deque>
#include <utility>

namespace bronx {
enum class FiberQueueResult { Success, Closed, Busy };

template<class T>
class BxFiberQueue {
public:
    explicit BxFiberQueue(size_t capacity) : capacity_(capacity ? capacity : 1) {}
    FiberQueueResult push_result(T value) {
        std::unique_lock<std::mutex> lock(mutex_);
        while (items_.size() >= capacity_ && !closed_) not_full_.wait(lock);
        if (closed_) return FiberQueueResult::Closed;
        items_.push_back(std::move(value)); not_empty_.notify_one(); return FiberQueueResult::Success;
    }
    bool push(T value) { return push_result(std::move(value)) == FiberQueueResult::Success; }
    FiberQueueResult try_push_result(T value) {
        std::unique_lock<std::mutex> lock(mutex_); if (closed_) return FiberQueueResult::Closed; if (items_.size() >= capacity_) return FiberQueueResult::Busy;
        items_.push_back(std::move(value)); not_empty_.notify_one(); return FiberQueueResult::Success;
    }
    bool try_push(T value) { return try_push_result(std::move(value)) == FiberQueueResult::Success; }
    FiberQueueResult pop_result(T& out) {
        std::unique_lock<std::mutex> lock(mutex_); while (items_.empty() && !closed_) not_empty_.wait(lock);
        if (items_.empty()) return FiberQueueResult::Closed;
        out = std::move(items_.front()); items_.pop_front(); not_full_.notify_one(); return FiberQueueResult::Success;
    }
    bool pop(T& out) { return pop_result(out) == FiberQueueResult::Success; }
    FiberQueueResult try_pop_result(T& out) { std::unique_lock<std::mutex> lock(mutex_); if (items_.empty()) return closed_ ? FiberQueueResult::Closed : FiberQueueResult::Busy; out=std::move(items_.front()); items_.pop_front(); not_full_.notify_one(); return FiberQueueResult::Success; }
    bool try_pop(T& out) { return try_pop_result(out) == FiberQueueResult::Success; }
    void close() { std::lock_guard<std::mutex> lock(mutex_); if (closed_) return; closed_=true; not_empty_.notify_all(); not_full_.notify_all(); }
    bool closed() const { std::lock_guard<std::mutex> lock(mutex_); return closed_; }
    size_t size() const { std::lock_guard<std::mutex> lock(mutex_); return items_.size(); }
    size_t capacity() const { return capacity_; }
private:
    size_t capacity_;
    // Queue bookkeeping never yields; full/empty waits release this short lock.
    mutable std::mutex mutex_;
    FiberCondition not_empty_, not_full_;
    std::deque<T> items_;
    bool closed_ = false;
};
}
