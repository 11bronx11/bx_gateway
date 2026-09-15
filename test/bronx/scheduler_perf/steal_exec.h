#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <sys/epoll.h>
#include "thread.h"
#include "fiber.h"
#include "sync.h"

namespace bronx {

// Benchmark-only replacement. Production exec.h is copied unchanged for FIFO.
class BxScheduler {
public:
    using ptr = std::shared_ptr<BxScheduler>;
    using MutexType = BxMutex;
    BxScheduler(size_t threads = 1, const std::string& name = "");
    virtual ~BxScheduler();
    const std::string& getName() const { return name_; }
    size_t getThreadCount() const { return threadCount_; }
    size_t getActiveThreadCount() const { return activeThreadCount_.load(); }
    size_t getIdleThreadCount() const { return idleThreadCount_.load(); }
    size_t getTaskCount();
    static BxScheduler* Current();
    static BxFiber* RootFiber();
    void start(bool bindWorkers = false);
    void stop();

    template<typename FiberOrCb>
    void post(FiberOrCb f, int thread = -1) {
        const size_t workerIndex = route(thread);
        auto& worker = *workers_[workerIndex];
        bool tickle;
        {
            MutexType::Lock lock(worker.mutex);
            tickle = worker.tasks.empty() || hasIdleWorker();
            ScheduleTask task(f, thread);
            if (task.cb || task.fiber) worker.tasks.push_back(task);
        }
        if (tickle) wakeForTask(workerIndex, thread != -1);
    }

    template<typename InputIterator>
    void post(InputIterator begin, InputIterator end) {
        const size_t workerIndex = route(-1);
        auto& worker = *workers_[workerIndex];
        bool tickle;
        {
            MutexType::Lock lock(worker.mutex);
            tickle = worker.tasks.empty() || hasIdleWorker();
            while (begin != end) {
                ScheduleTask task(&*begin, -1);
                if (task.cb || task.fiber) worker.tasks.push_back(task);
                ++begin;
            }
        }
        if (tickle) wakeForTask(workerIndex, false);
    }

protected:
    virtual void beforeStop() {}
    virtual void wakeup();
    virtual bool stopped();
    virtual void idle();
    void run(size_t index);
    bool hasIdleWorker() const { return idleThreadCount_ > 0; }
    int waitForEvents(int epfd, epoll_event* events, int count, int timeout);

private:
    struct ScheduleTask {
        BxFiber::ptr fiber;
        std::function<void()> cb;
        int thread;
        ScheduleTask(BxFiber::ptr f, int thr) : fiber(f), thread(thr) {}
        ScheduleTask(BxFiber::ptr* f, int thr) : thread(thr) { fiber.swap(*f); }
        ScheduleTask(std::function<void()> f, int thr) : cb(f), thread(thr) {}
        ScheduleTask(std::function<void()>* f, int thr) : thread(thr) { cb.swap(*f); }
        ScheduleTask() : thread(-1) {}
        void reset() { fiber = nullptr; cb = nullptr; thread = -1; }
    };
    struct alignas(64) Worker {
        MutexType mutex;
        std::deque<ScheduleTask> tasks;
        std::atomic<bool> waiting{false};
        int wakeFd = -1;
    };
    size_t route(int thread);
    bool take(size_t index, bool thief, ScheduleTask& task, bool& tickle);
    bool signalWorker(size_t index);
    void wakeForTask(size_t preferred, bool pinned);
    void wakeAll();
    MutexType mutex_;
    std::vector<BxThread::ptr> threads_;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::string name_;
    size_t threadCount_ = 0;
    std::atomic<size_t> activeThreadCount_{0};
    std::atomic<size_t> idleThreadCount_{0};
    std::vector<int> threadIds_;
    std::atomic<bool> stopping_{false};
    std::atomic<size_t> nextWorker_{0};
};
}
