#include "exec.h"
#include "log.h"
#include "macro.h"
#include "util.h"
#include "io_hook.h"
#include <mutex>
#include <thread>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace bronx {
static BxLogger::ptr g_logger = BRONX_LOG_NAME("system");
static thread_local BxScheduler* t_scheduler = nullptr;
static thread_local BxFiber* t_scheduler_fiber = nullptr;
static thread_local size_t t_worker = 0;

BxScheduler::BxScheduler(size_t threads, const std::string& name) : name_(name) {
    BRONX_ASSERT(threads > 0);
    BxThread::SetName(name_);
    threadCount_ = threads;
    for (size_t i = 0; i < threads; ++i) {
        auto worker = std::make_unique<Worker>();
        worker->wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        BRONX_ASSERT(worker->wakeFd >= 0);
        workers_.push_back(std::move(worker));
    }
}
BxScheduler::~BxScheduler() {
    BRONX_ASSERT(stopping_);
    for (auto& worker : workers_) close(worker->wakeFd);
    if (t_scheduler == Current()) t_scheduler = nullptr;
}
BxScheduler* BxScheduler::Current() { return t_scheduler; }
BxFiber* BxScheduler::RootFiber() { return t_scheduler_fiber; }

// Keep TLS reads out of migratable Fiber frames, as in Current().
[[gnu::noinline]] size_t BxScheduler::route(int thread) {
    if (thread != -1) {
        MutexType::Lock lock(mutex_);
        for (size_t i = 0; i < threadIds_.size(); ++i)
            if (threadIds_[i] == thread) return i;
        // Like FIFO, an unknown target stays queued and cannot execute.
        return 0;
    }
    if (Current() == this) return t_worker;
    return nextWorker_.fetch_add(1, std::memory_order_relaxed) % threadCount_;
}
void BxScheduler::start(bool bindWorkers) {
    MutexType::Lock lock(mutex_);
    if (stopping_) return;
    BRONX_ASSERT(threads_.empty());
    threads_.resize(threadCount_);
    unsigned ncpu = std::thread::hardware_concurrency();
    for (size_t i = 0; i < threadCount_; ++i) {
        auto body = [this, i] { run(i); };
        std::string name = name_ + "_" + std::to_string(i);
        if (bindWorkers && ncpu > 0) {
            BxThreadOptions opts;
            opts.cpuAffinity = int(i % ncpu);
            threads_[i].reset(new BxThread(body, name, opts));
        } else {
            threads_[i].reset(new BxThread(body, name));
        }
        threadIds_.push_back(threads_[i]->getId());
    }
}
size_t BxScheduler::getTaskCount() {
    size_t count = 0;
    for (auto& worker : workers_) {
        MutexType::Lock lock(worker->mutex);
        count += worker->tasks.size();
    }
    return count;
}
bool BxScheduler::stopped() {
    if (!stopping_) return false;
    // Hold every queue lock so dequeue -> active cannot escape the snapshot.
    std::vector<std::unique_lock<MutexType>> locks;
    for (auto& worker : workers_) locks.emplace_back(worker->mutex);
    for (auto& worker : workers_) if (!worker->tasks.empty()) return false;
    return activeThreadCount_ == 0;
}
bool BxScheduler::signalWorker(size_t index) {
    auto& worker = *workers_[index];
    if (!worker.waiting.load()) return false;
    const uint64_t one = 1;
    ssize_t rc;
    do { rc = write(worker.wakeFd, &one, sizeof(one)); } while (rc < 0 && errno == EINTR);
    BRONX_ASSERT(rc == sizeof(one) || (rc < 0 && errno == EAGAIN));
    return true;
}

void BxScheduler::wakeForTask(size_t preferred, bool pinned) {
    if (signalWorker(preferred) || pinned) return;
    for (size_t offset = 1; offset < threadCount_; ++offset) {
        if (signalWorker((preferred + offset) % threadCount_)) return;
    }
}

void BxScheduler::wakeup() {
    for (size_t index = 0; index < threadCount_; ++index) {
        if (signalWorker(index)) return;
    }
}

void BxScheduler::wakeAll() {
    for (size_t index = 0; index < threadCount_; ++index) signalWorker(index);
}

int BxScheduler::waitForEvents(int epfd, epoll_event* events, int count, int timeout) {
    // The epoll fd is pollable; each worker also owns a durable wake notification.
    // Only this worker drains its eventfd, so another worker cannot consume it.
    pollfd fds[2]{{epfd, POLLIN, 0}, {workers_[t_worker]->wakeFd, POLLIN, 0}};
    const int rc = poll(fds, 2, timeout);
    if (rc < 0) return rc;
    if (fds[1].revents & POLLIN) {
        uint64_t value;
        ssize_t readCount;
        do { readCount = read(fds[1].fd, &value, sizeof(value)); }
        while (readCount < 0 && errno == EINTR);
        BRONX_ASSERT(readCount == sizeof(value) || (readCount < 0 && errno == EAGAIN));
    }
    // Another worker may have consumed the shared I/O readiness meanwhile.
    return epoll_wait(epfd, events, count, 0);
}
void BxScheduler::stop() {
    BRONX_ASSERT(Current() != this);
    beforeStop();
    if (stopped()) return;
    stopping_ = true;
    wakeAll();
    std::vector<BxThread::ptr> threads;
    {
        MutexType::Lock lock(mutex_);
        threads.swap(threads_);
    }
    for (auto& thread : threads) thread->join();
}
void BxScheduler::idle() {
    while (!stopped()) BxFiber::yieldToSched();
}
bool BxScheduler::take(size_t index, bool thief, ScheduleTask& task, bool& tickle) {
    auto& worker = *workers_[index];
    MutexType::Lock lock(worker.mutex);
#ifdef STEAL_OWNER_LIFO
    const bool front = thief || threadCount_ == 1;
#else
    const bool front = true;
#endif
    size_t pos = front ? 0 : worker.tasks.size();
    while (front ? pos < worker.tasks.size() : pos > 0) {
        if (!front) --pos;
        auto it = worker.tasks.begin() + pos;
        if ((it->thread != -1) && (thief || it->thread != GetThreadId())) {
            tickle = true;
            if (front) ++pos;
            continue;
        }
        if (it->fiber) {
            if (it->fiber->getState() == BxFiber::FINISHED) {
                worker.tasks.erase(it);
                continue;
            }
            if (!it->fiber->tryActivate()) {
                tickle = true;
                if (front) ++pos;
                continue;
            }
        }
        task = *it;
        worker.tasks.erase(it);
        ++activeThreadCount_;
        tickle |= !worker.tasks.empty();
        return true;
    }
    return false;
}
void BxScheduler::run(size_t index) {
    bool old_hook = is_hook_enable();
    set_hook_enable(true);
    struct HookGuard { bool prev; ~HookGuard() { set_hook_enable(prev); } } guard{old_hook};
    t_scheduler = this;
    t_worker = index;
    t_scheduler_fiber = BxFiber::Current().get();
    BxFiber::ptr idle_fiber(new BxFiber(std::bind(&BxScheduler::idle, this)));
    BxFiber::ptr cb_fiber = nullptr;
    ScheduleTask task;
    size_t victim = index;
    while (true) {
        task.reset();
        bool tickle = false;
        auto findTask = [&] {
            if (take(index, false, task, tickle)) return true;
            for (size_t n = 0; n < threadCount_; ++n) {
                victim = (victim + 1) % threadCount_;
                if (victim != index && take(victim, true, task, tickle)) return true;
            }
            return false;
        };
        bool found = findTask();
        if (!found) {
            // Publish sleep intent before rescanning. A concurrent post either
            // appears in this scan or leaves a persistent eventfd notification.
            ++idleThreadCount_;
            workers_[index]->waiting = true;
            found = findTask();
            if (found) --idleThreadCount_;
        }
        if (found) workers_[index]->waiting = false;
        if (tickle) wakeup();
        // Keep Fiber allocation, resume, counters and wakeups identical to FIFO.
        if (task.fiber) {
            task.fiber->resumeActive();
            --activeThreadCount_;
            if (stopping_) wakeup();
            task.reset();
        } else if (task.cb) {
            if (cb_fiber) cb_fiber->reset(task.cb);
            else cb_fiber.reset(new BxFiber(task.cb));
            cb_fiber->resume();
            --activeThreadCount_;
            if (stopping_) wakeup();
            cb_fiber.reset();
            task.reset();
        } else {
            if (idle_fiber->getState() == BxFiber::FINISHED) {
                workers_[index]->waiting = false;
                --idleThreadCount_;
                wakeup();
                break;
            }
            idle_fiber->resume();
            --idleThreadCount_;
            workers_[index]->waiting = false;
        }
    }
}
}
