#pragma once

#include "fiber.h"
#include "io_hook.h"
#include "reactor.h"
#include "fd_context.h"
#include <sys/eventfd.h>
#include <unistd.h>
#include <cerrno>
#include <deque>
#include <mutex>
#include <system_error>
#include <stdexcept>
#include <exception>

namespace bronx {

namespace detail {
enum class FiberWaitStage { BeforeWait, Cancelled };
using FiberWaitObserver = void(*)(int, FiberWaitStage);
inline std::atomic<FiberWaitObserver> g_fiberWaitObserver{nullptr};
inline void SetFiberWaitObserverForTest(FiberWaitObserver observer) {
    g_fiberWaitObserver.store(observer, std::memory_order_release);
}
inline void ObserveFiberWait(int fd, FiberWaitStage stage) {
    if (auto observer = g_fiberWaitObserver.load(std::memory_order_acquire)) observer(fd, stage);
}

class FiberWaitNode : public std::enable_shared_from_this<FiberWaitNode> {
public:
    enum class State { Waiting, Notified, Cancelled };

    FiberWaitNode() : fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)), fiber_(BxFiber::Current()) {
        if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "fiber wait eventfd");
        auto ctx = FdMgr::GetInstance()->get(fd_, true);
        if (!ctx || ctx->isClose()) { FdMgr::GetInstance()->del(fd_); ::close(fd_); fd_ = -1; throw std::system_error(ENOMEM, std::generic_category(), "fiber wait fdctx"); }
        ctx->setHookNonblock(true); ctx->setSysNonblock(true); ctx->setUserNonblock(false);
    }
    ~FiberWaitNode() { if (fd_ >= 0) { FdMgr::GetInstance()->del(fd_); ::close(fd_); } }
    FiberWaitNode(const FiberWaitNode&) = delete;
    int fd() const { return fd_; }
    BxFiber::ptr fiber() const { return fiber_; }
    bool notify() {
        { std::lock_guard<std::mutex> lock(mutex_); if (state_ != State::Waiting) return false; state_ = State::Notified; }
        uint64_t one = 1;
        while (write_f(fd_, &one, sizeof(one)) < 0 && errno == EINTR) {}
        return true;
    }
    void cancel() { std::lock_guard<std::mutex> lock(mutex_); if (state_ == State::Waiting) state_ = State::Cancelled; }
    State state() const { std::lock_guard<std::mutex> lock(mutex_); return state_; }
    void wait() {
        if (!BxIoManager::Current() || !BxFiber::Current() || !is_hook_enable())
            throw std::logic_error("Fiber wait requires an active BxIoManager fiber");
        ObserveFiberWait(fd_, FiberWaitStage::BeforeWait);
        uint64_t value = 0;
        while (true) {
            ssize_t n = ::read(fd_, &value, sizeof(value));
            if (n == (ssize_t)sizeof(value)) break;
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == ECANCELED) {
                ObserveFiberWait(fd_, FiberWaitStage::Cancelled);
                cancel();
                // A committed notification (including mutex ownership) wins.
                if (state() == State::Notified) return;
                throw std::system_error(ECANCELED, std::generic_category(), "fiber wait canceled");
            }
            if (n < 0) { cancel(); throw std::system_error(errno, std::generic_category(), "fiber wait"); }
            cancel(); throw std::runtime_error("short fiber wait eventfd read");
        }
        if (state() == State::Cancelled) throw std::system_error(ECANCELED, std::generic_category(), "fiber wait canceled");
    }
private:
    int fd_ = -1;
    BxFiber::ptr fiber_;
    mutable std::mutex mutex_;
    State state_ = State::Waiting;
};
}

class FiberMutex {
public:
    using Lock = std::unique_lock<FiberMutex>;
    void lock() {
        auto self = BxFiber::Current();
        while (true) {
            std::shared_ptr<detail::FiberWaitNode> waiter;
            { std::lock_guard<std::mutex> lock(mutex_);
              if (!owner_) { owner_ = self; return; }
              if (!BxIoManager::Current() || !is_hook_enable()) throw std::logic_error("FiberMutex::lock requires an IoManager fiber when contended");
              if (owner_.get() == self.get()) throw std::system_error(EDEADLK, std::generic_category(), "recursive FiberMutex");
              waiter = std::make_shared<detail::FiberWaitNode>(); waiters_.push_back(waiter); }
            try { waiter->wait(); std::lock_guard<std::mutex> lock(mutex_); return; }
            catch (...) { std::lock_guard<std::mutex> lock(mutex_); erase(waiter); throw; }
        }
    }
    bool try_lock() {
        auto self = BxFiber::Current(); std::lock_guard<std::mutex> lock(mutex_);
        if (owner_) return false; owner_ = self; return true;
    }
    void unlock() {
        { std::lock_guard<std::mutex> lock(mutex_);
          auto self = BxFiber::Current();
          if (!owner_ || owner_.get() != self.get()) throw std::system_error(EPERM, std::generic_category(), "FiberMutex owner");
          owner_.reset();
          while (!waiters_.empty()) {
              auto next = waiters_.front();
              waiters_.pop_front();
              owner_ = next->fiber();
              if (next->notify()) break;
              owner_.reset();
          }
        }
    }
    bool owns_lock() const { auto self = BxFiber::Current(); std::lock_guard<std::mutex> lock(mutex_); return owner_.get() == self.get(); }
private:
    void erase(const std::shared_ptr<detail::FiberWaitNode>& n) { for (auto i=waiters_.begin(); i!=waiters_.end(); ++i) if (*i == n) { waiters_.erase(i); return; } }
    mutable std::mutex mutex_;
    BxFiber::ptr owner_;
    std::deque<std::shared_ptr<detail::FiberWaitNode>> waiters_;
};

class FiberCondition {
public:
    template<class Mutex>
    void wait(std::unique_lock<Mutex>& lock) {
        if (!lock.owns_lock()) throw std::system_error(EPERM, std::generic_category(), "condition requires lock");
        auto node = std::make_shared<detail::FiberWaitNode>();
        { std::lock_guard<std::mutex> guard(mutex_); waiters_.push_back(node); }
        lock.unlock();
        std::exception_ptr error;
        try { node->wait(); }
        catch (...) {
            { std::lock_guard<std::mutex> guard(mutex_); erase(node); }
            error = std::current_exception();
        }
        // Reacquisition can migrate. Leave the thread-local catch context first.
        lock.lock();
        if (error) std::rethrow_exception(error);
    }
    template<class Mutex, class Pred>
    void wait(std::unique_lock<Mutex>& lock, Pred pred) { while (!pred()) wait(lock); }
    void notify_one() {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!waiters_.empty()) {
            auto node = waiters_.front();
            waiters_.pop_front();
            if (node->notify()) return;
        }
    }
    void notify_all() { std::deque<std::shared_ptr<detail::FiberWaitNode>> nodes; { std::lock_guard<std::mutex> lock(mutex_); nodes.swap(waiters_); } for (auto& n:nodes) n->notify(); }
private:
    void erase(const std::shared_ptr<detail::FiberWaitNode>& n) { for (auto i=waiters_.begin(); i!=waiters_.end(); ++i) if (*i==n) { waiters_.erase(i); return; } }
    std::mutex mutex_;
    std::deque<std::shared_ptr<detail::FiberWaitNode>> waiters_;
};
}
