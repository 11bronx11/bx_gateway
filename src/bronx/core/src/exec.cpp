#include "exec.h"
#include "config.h"
#include "macro.h"
#include "log.h"
#include "io_hook.h"
#include "util.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <poll.h>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <sys/eventfd.h>
#include <unistd.h>

namespace bronx {

template<>
class LexicalCast<std::string, BxScheduler::Mode> {
public:
    BxScheduler::Mode operator()(const std::string& value) const {
        if (value == "shared") return BxScheduler::Mode::SharedFifo;
        if (value == "work_stealing") return BxScheduler::Mode::WorkStealing;
        throw std::invalid_argument("scheduler.mode must be shared or work_stealing");
    }
};

template<>
class LexicalCast<BxScheduler::Mode, std::string> {
public:
    std::string operator()(BxScheduler::Mode mode) const {
        return mode == BxScheduler::Mode::WorkStealing ? "work_stealing" : "shared";
    }
};

static const auto g_scheduler_mode = BxConfig::Lookup<BxScheduler::Mode>(
    "scheduler.mode", BxScheduler::Mode::SharedFifo,
    "shared or work_stealing; read when a scheduler is constructed");

BxScheduler::Mode BxScheduler::DefaultMode() { return g_scheduler_mode->getValue(); }

static thread_local BxScheduler* t_scheduler = nullptr;
static thread_local BxFiber* t_scheduler_fiber = nullptr;
static thread_local size_t t_worker = 0;

BxScheduler::Worker::Worker() {
    wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeFd < 0) throw std::system_error(errno, std::generic_category(), "eventfd");
}
BxScheduler::Worker::~Worker() { close(wakeFd); }

BxScheduler::BxScheduler(size_t threads, const std::string& name, Mode mode)
    : name_(name), threadCount_(threads), mode_(mode) {
    if (!threads) throw std::invalid_argument("scheduler needs at least one worker");
    BxThread::SetName(name_);
    for (size_t i = 0; i < threads; ++i) {
        workers_.push_back(std::make_unique<Worker>());
        workers_.back()->victim = i;
    }
}

BxScheduler::~BxScheduler() { BRONX_ASSERT(stopping_); }
BxScheduler* BxScheduler::Current() { return t_scheduler; }
BxFiber* BxScheduler::RootFiber() { return t_scheduler_fiber; }

// A migratable Fiber frame must not cache a worker's TLS address.
[[gnu::noinline]] size_t BxScheduler::route(int thread) const {
    if (thread != -1) {
        for (size_t i = 0; i < threadCount_; ++i) {
            if (workers_[i]->thread.load() == thread)
                return mode_ == Mode::SharedFifo || threadCount_ == 1 ? threadCount_ : i;
        }
        return threadCount_ + 1;
    }
    if (mode_ == Mode::WorkStealing && threadCount_ > 1 && Current() == this)
        return t_worker;
    return threadCount_;
}

void BxScheduler::start(bool bindWorkers) {
    MutexType::Lock lock(mutex_);
    if (started_ || stopping_) return;
    started_ = true;
    const unsigned ncpu = std::thread::hardware_concurrency();
    for (size_t i = 0; i < threadCount_; ++i) {
        auto body = [this, i] { run(i); };
        const auto name = name_ + "_" + std::to_string(i);
        BxThreadOptions opts;
        if (bindWorkers && ncpu) opts.cpuAffinity = int(i % ncpu);
        threads_.push_back(std::make_shared<BxThread>(body, name, opts));
        workers_[i]->thread = threads_.back()->getId();
    }
}

size_t BxScheduler::getTaskCount() {
    size_t count = 0;
    for (size_t i = 0; i <= threadCount_; ++i) {
        auto& queue = queueAt(i);
        MutexType::Lock lock(queue.mutex);
        count += queue.tasks.size();
    }
    return count;
}

BxScheduler::QueueStats BxScheduler::getQueueStats() const {
    QueueStats stats;
    for (const auto& worker : workers_) {
        stats.local += worker->local.load(std::memory_order_relaxed);
        stats.injected += worker->injected.load(std::memory_order_relaxed);
        stats.stealAttempts += worker->stealAttempts.load(std::memory_order_relaxed);
        stats.stolen += worker->stolen.load(std::memory_order_relaxed);
    }
    return stats;
}

bool BxScheduler::stopped() {
    if (closed_) return true;
    if (!stopping_) return false;
    // Lock order is injection -> workers. Dequeue and Reactor handoff publish
    // active work under these same locks before removing pending work.
    MutexType::Lock shared(injection_.mutex);
    std::vector<std::unique_lock<MutexType>> locks;
    locks.reserve(threadCount_);
    for (auto& worker : workers_) locks.emplace_back(worker->queue.mutex);
    if (!injection_.tasks.empty() || activeThreadCount_ || hasPendingWork()) return false;
    for (const auto& worker : workers_) if (!worker->queue.tasks.empty()) return false;
    closed_ = true;
    return true;
}

bool BxScheduler::beginEventBatch() {
    MutexType::Lock lock(injection_.mutex);
    if (closed_) return false;
    ++activeThreadCount_;
    return true;
}

void BxScheduler::endWork(bool notify) {
    --activeThreadCount_;
    if (notify && (stopping_ || pendingResumes_ != 0)) wakeAll();
}

bool BxScheduler::signalWorker(size_t index) {
    auto& worker = *workers_[index];
    if (!worker.waiting.exchange(false)) return false;
    const uint64_t one = 1;
    ssize_t rc;
    do { rc = write(worker.wakeFd, &one, sizeof(one)); } while (rc < 0 && errno == EINTR);
    if (rc != sizeof(one) && !(rc < 0 && errno == EAGAIN)) std::abort();
    return true;
}

void BxScheduler::wakeForTasks(size_t preferred, int thread, size_t count) {
    if (thread != -1) {
        for (size_t i = 0; i < threadCount_; ++i)
            if (workers_[i]->thread == thread) { signalWorker(i); return; }
        return;
    }
    if (!hasIdleWorker()) return;
    const size_t start = preferred < threadCount_ ? preferred : 0;
    for (size_t n = 0; n < threadCount_ && count; ++n)
        if (signalWorker((start + n) % threadCount_)) --count;
}

void BxScheduler::wakeup() { wakeForTasks(threadCount_, -1, 1); }
void BxScheduler::wakeAll() {
    for (size_t i = 0; i < threadCount_; ++i) signalWorker(i);
}

int BxScheduler::waitForEvents(int epfd, epoll_event* events, int count, int timeout) {
    pollfd fds[2]{{workers_[t_worker]->wakeFd, POLLIN, 0}, {epfd, POLLIN, 0}};
    const int rc = poll(fds, epfd < 0 ? 1 : 2, timeout);
    if (rc < 0) return rc;
    if (fds[0].revents & POLLIN) {
        uint64_t value;
        ssize_t size;
        do { size = read(fds[0].fd, &value, sizeof(value)); } while (size < 0 && errno == EINTR);
        if (size != sizeof(value) && !(size < 0 && errno == EAGAIN)) std::abort();
    }
    return epfd < 0 ? 0 : epoll_wait(epfd, events, count, 0);
}

void BxScheduler::stop() {
    if (Current() == this) throw std::logic_error("stop must run outside its scheduler");
    std::lock_guard joinLock(stopMutex_);
    if (closed_ && threads_.empty()) return;
    start();
    beforeStop();
    stopping_ = true;
    wakeAll();
    for (auto& thread : threads_) thread->join();
    threads_.clear();
}

void BxScheduler::idle() {
    while (!stopped()) {
        waitForEvents(-1, nullptr, 0, -1);
        BxFiber::yieldToSched();
    }
}

bool BxScheduler::takeLocked(Queue& queue, int thread, bool thief, ScheduleTask& task) {
    auto it = queue.tasks.begin();
    while (it != queue.tasks.end()) {
        if (it->thread != -1 && (thief || it->thread != thread)) { ++it; continue; }
        if (it->fiber) {
            if (it->fiber->getState() == BxFiber::FINISHED) {
                if (it->awaitingPublication) --pendingResumes_;
                it = queue.tasks.erase(it);
                continue;
            }
            if (!it->fiber->tryActivate()) {
                if (!it->awaitingPublication) {
                    it->awaitingPublication = true;
                    ++pendingResumes_;
                }
                // Pair retry registration with endWork's publication wakeup.
                if (it->fiber->getState() != BxFiber::ACTIVE) continue;
                ++it;
                continue;
            }
        }
        if (it->awaitingPublication) --pendingResumes_;
        ++activeThreadCount_;
        task = std::move(*it);
        queue.tasks.erase(it);
        return true;
    }
    return false;
}

bool BxScheduler::takeLocal(size_t index, bool thief, ScheduleTask& task) {
    auto& worker = *workers_[index];
    MutexType::Lock lock(worker.queue.mutex);
    return takeLocked(worker.queue, worker.thread, thief, task);
}

bool BxScheduler::takeInjected(size_t index, ScheduleTask& task) {
    auto& worker = *workers_[index];
    size_t transferred = 0;
    bool found;
    {
        MutexType::Lock lock(injection_.mutex);
        found = takeLocked(injection_, worker.thread, false, task);
        if (found && mode_ == Mode::WorkStealing && threadCount_ > 1) {
            MutexType::Lock local(worker.queue.mutex);
            // Bound both lock hold time and external work held by one owner.
            while (transferred < 15 && !injection_.tasks.empty()) {
                worker.queue.tasks.push_back(std::move(injection_.tasks.front()));
                injection_.tasks.pop_front();
                ++transferred;
            }
        }
    }
    if (transferred) wakeForTasks(index, -1, transferred);
    if (found) worker.injected.fetch_add(1, std::memory_order_relaxed);
    return found;
}

bool BxScheduler::findTask(size_t index, ScheduleTask& task) {
    if (mode_ == Mode::SharedFifo || threadCount_ == 1) return takeInjected(index, task);
    auto& worker = *workers_[index];
    if (worker.localRuns >= 32) {
        worker.localRuns = 0;
        if (takeInjected(index, task)) return true;
    }
    if (takeLocal(index, false, task)) {
        ++worker.localRuns;
        worker.local.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    worker.localRuns = 0;
    if (takeInjected(index, task)) return true;
    for (size_t n = 0; n < threadCount_; ++n) {
        worker.victim = (worker.victim + 1) % threadCount_;
        if (worker.victim == index) continue;
        worker.stealAttempts.fetch_add(1, std::memory_order_relaxed);
        if (takeLocal(worker.victim, true, task)) {
            worker.stolen.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

void BxScheduler::run(size_t index) {
    const bool oldHook = is_hook_enable();
    set_hook_enable(true);
    struct Guard {
        bool hook;
        ~Guard() {
            t_scheduler = nullptr;
            t_scheduler_fiber = nullptr;
            set_hook_enable(hook);
        }
    } guard{oldHook};
    t_scheduler = this;
    t_worker = index;
    t_scheduler_fiber = BxFiber::Current().get();
    workers_[index]->thread = GetThreadId();
    auto idleFiber = std::make_shared<BxFiber>([this] { idle(); });
    while (true) {
        ScheduleTask task;
        bool found = findTask(index, task);
        if (!found) {
            ++idleThreadCount_;
            workers_[index]->waiting = true;
            // A post either precedes this full rescan or signals this worker's
            // persistent eventfd after observing its published sleep intent.
            found = findTask(index, task);
            if (found) {
                workers_[index]->waiting = false;
                --idleThreadCount_;
            }
        }
        if (found) {
            if (task.fiber) task.fiber->resumeActive();
            else {
                auto callback = std::make_shared<BxFiber>(std::move(task.cb));
                callback->resume();
            }
            endWork();
        } else {
            idleFiber->resume();
            workers_[index]->waiting = false;
            --idleThreadCount_;
            if (idleFiber->getState() == BxFiber::FINISHED) {
                wakeAll();
                break;
            }
        }
    }
}

}
