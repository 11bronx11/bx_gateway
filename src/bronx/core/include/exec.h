#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <sys/epoll.h>
#include "thread.h"
#include "fiber.h"
#include "sync.h"

namespace bronx {

class BxScheduler {
public:
    using ptr = std::shared_ptr<BxScheduler>;
    using MutexType = BxMutex;
    enum class Mode { SharedFifo, WorkStealing };

    // Read framework scheduler.mode for new instances; existing queues never switch.
    static Mode DefaultMode();
    BxScheduler(size_t threads = 1, const std::string& name = "",
                Mode mode = DefaultMode());
    virtual ~BxScheduler();

    const std::string& getName() const { return name_; }
    Mode getMode() const { return mode_; }
    size_t getThreadCount() const { return threadCount_; }
    size_t getActiveThreadCount() const { return activeThreadCount_.load(); }
    size_t getIdleThreadCount() const { return idleThreadCount_.load(); }
    size_t getTaskCount();

    struct QueueStats {
        uint64_t local = 0;
        uint64_t injected = 0;
        uint64_t stealAttempts = 0;
        uint64_t stolen = 0;
    };
    QueueStats getQueueStats() const;

    static BxScheduler* Current();
    static BxFiber* RootFiber();
    void start(bool bindWorkers = false);
    // Management-thread operation. Stop external producers before joining;
    // continuations may still post while accepted work drains.
    void stop();

    // thread is an OS thread id, never a worker index. Invalid targets, empty
    // tasks and submissions after quiescence return false. Pointer inputs are
    // consumed only on acceptance. Single-worker ordering remains FIFO.
    template<typename FiberOrCb>
    bool post(FiberOrCb f, int thread = -1) {
        const size_t index = route(thread);
        if (index > threadCount_) return false;
        auto& queue = queueAt(index);
        {
            MutexType::Lock lock(queue.mutex);
            if (closed_) return false;
            ScheduleTask task(std::move(f), thread);
            if (!task.cb && !task.fiber) return false;
            queue.tasks.push_back(std::move(task));
        }
        wakeForTasks(index, thread, 1);
        return true;
    }

    template<typename InputIterator>
    bool post(InputIterator begin, InputIterator end) {
        const size_t index = route(-1);
        auto& queue = queueAt(index);
        size_t count = 0;
        {
            MutexType::Lock lock(queue.mutex);
            if (closed_) return false;
            while (begin != end) {
                ScheduleTask task(&*begin, -1);
                if (task.cb || task.fiber) {
                    queue.tasks.push_back(std::move(task));
                    ++count;
                }
                ++begin;
            }
        }
        if (count) wakeForTasks(index, -1, count);
        return count != 0;
    }

protected:
    virtual void beforeStop() {}
    virtual void wakeup();
    virtual bool stopped();
    virtual bool hasPendingWork() { return false; }
    virtual void idle();
    bool hasIdleWorker() const { return idleThreadCount_ > 0; }
    int waitForEvents(int epfd, epoll_event* events, int count, int timeout);
    // Protect the transfer from Reactor-owned events/timers into runnable tasks.
    bool beginEventBatch();
    void endWork(bool notify = true);

private:
    struct ScheduleTask {
        BxFiber::ptr fiber;
        std::function<void()> cb;
        int thread = -1;
        bool awaitingPublication = false;
        ScheduleTask() = default;
        ScheduleTask(BxFiber::ptr f, int thr) : fiber(std::move(f)), thread(thr) {}
        ScheduleTask(BxFiber::ptr* f, int thr) : thread(thr) { fiber.swap(*f); }
        ScheduleTask(std::function<void()> f, int thr) : cb(std::move(f)), thread(thr) {}
        ScheduleTask(std::function<void()>* f, int thr) : thread(thr) { cb.swap(*f); }
    };
    struct Queue {
        MutexType mutex;
        std::deque<ScheduleTask> tasks;
    };
    struct alignas(64) Worker {
        Worker();
        ~Worker();
        Queue queue;
        std::atomic<int> thread{-1};
        std::atomic<bool> waiting{false};
        int wakeFd = -1;
        size_t victim = 0;
        size_t localRuns = 0;
        std::atomic<uint64_t> local{0}, injected{0}, stealAttempts{0}, stolen{0};
    };

    size_t route(int thread) const;
    Queue& queueAt(size_t index) { return index == threadCount_ ? injection_ : workers_[index]->queue; }
    bool takeLocked(Queue& queue, int thread, bool thief, ScheduleTask& task);
    bool takeLocal(size_t index, bool thief, ScheduleTask& task);
    bool takeInjected(size_t index, ScheduleTask& task);
    bool findTask(size_t index, ScheduleTask& task);
    bool signalWorker(size_t index);
    void wakeForTasks(size_t preferred, int thread, size_t count);
    void wakeAll();
    void run(size_t index);

    MutexType mutex_;
    std::mutex stopMutex_;
    std::vector<BxThread::ptr> threads_;
    std::vector<std::unique_ptr<Worker>> workers_;
    Queue injection_;
    std::string name_;
    const size_t threadCount_;
    const Mode mode_;
    bool started_ = false;
    std::atomic<size_t> activeThreadCount_{0}, idleThreadCount_{0};
    std::atomic<bool> stopping_{false}, closed_{false};
    std::atomic<size_t> pendingResumes_{0};
};

}
