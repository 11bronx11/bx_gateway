#pragma once
#include "fiber_queue.h"
#include "log.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>

namespace bronx {
class TaskQueue;
class QueueHandle;
inline thread_local TaskQueue* t_taskQueue = nullptr;

class TaskScope : public std::enable_shared_from_this<TaskScope> {
public:
    using ptr = std::shared_ptr<TaskScope>;
    explicit TaskScope(BxIoManager* iom) : iom_(iom) {}
    ~TaskScope() { requestClose(); }
    std::shared_ptr<TaskQueue> createQueue(size_t capacity, size_t consumers);
    void requestClose() noexcept;
    bool join();
    bool closed() const { return closed_.load(); }
private:
    friend class TaskQueue;
    BxIoManager* iom_ = nullptr;
    std::mutex mutex_;
    std::vector<std::weak_ptr<TaskQueue>> queues_;
    std::atomic<bool> closed_{false};
};

class TaskQueue : public std::enable_shared_from_this<TaskQueue> {
public:
    using Task = std::function<void()>;
    using ptr = std::shared_ptr<TaskQueue>;
    ~TaskQueue() { requestClose(); }
    QueueHandle handle();
    bool submit(Task task);
    bool trySubmit(Task task);
    void requestClose() noexcept;
    bool join();
    size_t accepted() const { return accepted_.load(); }
    size_t completed() const { return completed_.load(); }
    bool closed() const { return closed_.load(); }
private:
    friend class TaskScope; friend class QueueHandle;
    TaskQueue(BxIoManager* iom, size_t capacity, size_t consumers) : iom_(iom), queue_(capacity), consumers_(consumers ? consumers : 1), remaining_(consumers_) {}
    void start();
    void consumer();
    BxIoManager* iom_;
    BxFiberQueue<Task> queue_;
    size_t consumers_;
    std::atomic<size_t> accepted_{0}, completed_{0};
    std::atomic<size_t> remaining_;
    std::atomic<bool> started_{false}, closed_{false};
    std::mutex joinMutex_; std::condition_variable joinCv_;
};

class QueueHandle {
public:
    QueueHandle() = default; explicit QueueHandle(std::weak_ptr<TaskQueue> q) : queue_(std::move(q)) {}
    bool submit(TaskQueue::Task task) const { if (auto q=queue_.lock()) return q->submit(std::move(task)); return false; }
    bool trySubmit(TaskQueue::Task task) const { if (auto q=queue_.lock()) return q->trySubmit(std::move(task)); return false; }
    bool closed() const { auto q=queue_.lock(); return !q || q->closed(); }
private: std::weak_ptr<TaskQueue> queue_;
};

inline std::shared_ptr<TaskQueue> TaskScope::createQueue(size_t capacity, size_t consumers) {
    if (closed_.load() || !iom_) return nullptr;
    auto q = std::shared_ptr<TaskQueue>(new TaskQueue(iom_, capacity, consumers));
    { std::lock_guard<std::mutex> lock(mutex_); if (closed_.load()) return nullptr; queues_.push_back(q); }
    q->start(); return q;
}
inline void TaskScope::requestClose() noexcept { bool expected=false; if (!closed_.compare_exchange_strong(expected,true)) return; std::vector<std::shared_ptr<TaskQueue>> qs; { std::lock_guard<std::mutex> lock(mutex_); for(auto& w:queues_) if(auto q=w.lock()) qs.push_back(q); } for(auto& q:qs) q->requestClose(); }
inline bool TaskScope::join() { std::vector<std::shared_ptr<TaskQueue>> qs; { std::lock_guard<std::mutex> lock(mutex_); for (auto& w: queues_) if (auto q=w.lock()) qs.push_back(q); } for (auto& q:qs) q->join(); return true; }
inline QueueHandle TaskQueue::handle() { return QueueHandle(shared_from_this()); }
inline bool TaskQueue::submit(Task task) { if (!task || closed_.load()) return false; if (!queue_.push(std::move(task))) return false; accepted_.fetch_add(1); return true; }
inline bool TaskQueue::trySubmit(Task task) { if (!task || closed_.load()) return false; if (!queue_.try_push(std::move(task))) return false; accepted_.fetch_add(1); return true; }
inline void TaskQueue::start() { bool expected=false; if (!started_.compare_exchange_strong(expected,true)) return; for(size_t i=0;i<consumers_;++i) iom_->post([self=shared_from_this()]{ self->consumer(); }); }
inline void TaskQueue::consumer() { t_taskQueue = this; Task task; while(queue_.pop(task)) { try { task(); } catch(const std::exception& e) { BRONX_LOG_ERROR(BRONX_LOG_ROOT()) << "task queue task failed: " << e.what(); } catch(...) { BRONX_LOG_ERROR(BRONX_LOG_ROOT()) << "task queue task failed"; } completed_.fetch_add(1); task={}; } t_taskQueue = nullptr; if (remaining_.fetch_sub(1)==1) joinCv_.notify_all(); }
inline void TaskQueue::requestClose() noexcept { bool expected=false; if (!closed_.compare_exchange_strong(expected,true)) return; queue_.close(); }
inline bool TaskQueue::join() { if (t_taskQueue == this) return false; if (BxIoManager::Current() && BxFiber::Current()) { while (remaining_.load()!=0) { BxFiber::yieldToSched(); } return true; } std::unique_lock<std::mutex> lock(joinMutex_); joinCv_.wait(lock,[this]{return remaining_.load()==0;}); return true; }
inline TaskScope::ptr MakeTaskScope(BxIoManager* iom) { return std::make_shared<TaskScope>(iom); }
}
