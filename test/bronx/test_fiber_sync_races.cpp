#include "lifecycle_test_util.h"
#include "fiber_sync.h"

using namespace bronx;
using namespace lifecycle_test;

static std::function<void(int, detail::FiberWaitStage)> observe;
static void observer(int fd, detail::FiberWaitStage stage) { observe(fd, stage); }

static void held_migration() {
    BxIoManager iom(2, "lock-migration", false, bronx_test::schedulerMode());
    auto ids = workers(iom);
    FiberMutex mutex;
    std::atomic<bool> held{false};
    int count = 0;
    auto owner = std::make_shared<BxFiber>([&] {
        FiberMutex::Lock lock(mutex);
        held = true;
        BxFiber::yieldToSched();
        require(GetThreadId() == ids[1], "held mutex did not migrate");
        require(mutex.owns_lock(), "mutex lost its migrating owner");
    });
    iom.post(owner, ids[0]);
    await([&] { return held && owner->getState() == BxFiber::SUSPENDED; }, "owner not parked");
    std::vector<BxFiber::ptr> waiters;
    for (int i = 0; i < 8; ++i) {
        auto waiter = std::make_shared<BxFiber>([&, i] {
            FiberMutex::Lock lock(mutex);
            TEST_CHECK_EQ(count++, i);
            require(mutex.owns_lock(), "handoff did not transfer ownership");
            migrate(iom, GetThreadId() == ids[0] ? ids[1] : ids[0]);
            require(mutex.owns_lock(), "handoff owner could not migrate");
        });
        waiters.push_back(waiter);
        iom.post(waiter);
        await([&] { return iom.getPendingEventCount() == size_t(i + 1); }, "mutex contender not blocked");
    }
    iom.post(owner, ids[1]);
    iom.stop();
    TEST_CHECK_EQ(count, 8);
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void condition_timing() {
    BxIoManager iom(2, "condition-timing", false, bronx_test::schedulerMode());
    FiberMutex mutex;
    FiberCondition condition;
    std::atomic<bool> early{false};
    observe = [&](int, detail::FiberWaitStage stage) {
        if (stage == detail::FiberWaitStage::BeforeWait && !early.exchange(true)) condition.notify_one();
    };
    detail::SetFiberWaitObserverForTest(observer);
    std::atomic<bool> done{false};
    iom.post([&] { FiberMutex::Lock lock(mutex); condition.wait(lock); done = true; });
    await([&] { return done.load(); }, "notify before read was lost");
    detail::SetFiberWaitObserverForTest(nullptr);
    std::atomic<int> ready{0}, resumed{0};
    bool released = false;
    for (int i = 0; i < 8; ++i) iom.post([&] {
        FiberMutex::Lock lock(mutex);
        ++ready;
        condition.wait(lock, [&] { return released; });
        require(mutex.owns_lock(), "condition did not reacquire mutex");
        ++resumed;
    });
    await([&] { return ready == 8 && iom.getPendingEventCount() == 8; }, "condition waiters not blocked");
    iom.post([&] { FiberMutex::Lock lock(mutex); released = true; condition.notify_one(); });
    await([&] { return resumed == 1; }, "notify_one did not release one waiter");
    iom.post([&] { FiberMutex::Lock lock(mutex); condition.notify_all(); });
    iom.stop();
    TEST_CHECK_EQ(resumed.load(), 8);
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void cancel_handoff() {
    BxIoManager iom(2, "cancel-handoff", false, bronx_test::schedulerMode());
    FiberMutex mutex;
    std::atomic<int> fd{-1};
    std::atomic<bool> cancelledRead{false}, release{false};
    observe = [&](int value, detail::FiberWaitStage stage) {
        if (stage == detail::FiberWaitStage::BeforeWait) fd = value;
        else { cancelledRead = true; release.wait(false); }
    };
    detail::SetFiberWaitObserverForTest(observer);
    mutex.lock();
    std::atomic<bool> acquired{false};
    iom.post([&] {
        try { FiberMutex::Lock lock(mutex); acquired = true; }
        catch (...) { TEST_FAIL("notification won handoff but waiter threw cancellation"); }
    });
    await([&] { return fd >= 0 && iom.getPendingEventCount() == 1; }, "contender not armed");
    require(iom.abortAll(fd), "could not cancel mutex wait");
    await([&] { return cancelledRead.load(); }, "cancel did not reach arbitration");
    mutex.unlock();
    release = true;
    release.notify_all();
    iom.stop();
    detail::SetFiberWaitObserverForTest(nullptr);
    TEST_CHECK(acquired.load());
    const bool reusable = mutex.try_lock();
    TEST_CHECK(reusable);
    if (reusable) mutex.unlock();
}

static void cancel_condition() {
    BxIoManager iom(2, "condition-cancel", false, bronx_test::schedulerMode());
    const auto ids = workers(iom);
    FiberMutex mutex;
    FiberCondition condition;
    std::atomic<int> fd{-1};
    std::atomic<int> waitingThread{0};
    observe = [&](int value, detail::FiberWaitStage stage) {
        if (stage == detail::FiberWaitStage::BeforeWait) { waitingThread = GetThreadId(); fd = value; }
    };
    detail::SetFiberWaitObserverForTest(observer);
    std::atomic<bool> cancelled{false};
    auto waiter = std::make_shared<BxFiber>([&] {
        FiberMutex::Lock lock(mutex);
        try { condition.wait(lock); TEST_FAIL("condition cancellation was lost"); }
        catch (const std::system_error& e) {
            TEST_CHECK_EQ(e.code().value(), ECANCELED);
            require(lock.owns_lock() && mutex.owns_lock(), "cancel did not reacquire condition mutex");
            cancelled = true;
        }
    });
    iom.post(waiter);
    await([&] { return fd >= 0 && iom.getPendingEventCount() == 1; }, "condition wait not armed");
    const int conditionFd = fd;
    mutex.lock();
    require(iom.abortAll(conditionFd), "condition abort failed");
    await([&] { return fd != conditionFd && iom.getPendingEventCount() == 1; }, "cancel did not contend for mutex");
    await([&] { return waiter->getState() == BxFiber::SUSPENDED; }, "reacquisition did not suspend");
    require(iom.dropEvent(fd, BxIoManager::EV_IN), "reacquisition detach failed");
    const int target = waitingThread == ids[0] ? ids[1] : ids[0];
    // A cancelled waiter must not hold the condition's internal mutex while reacquiring.
    condition.notify_all();
    mutex.unlock();
    iom.post(waiter, target);
    await([&] { return cancelled.load(); }, "condition cancellation deadlocked");
    iom.stop();
    detail::SetFiberWaitObserverForTest(nullptr);
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void condition_notify_cancel() {
    BxIoManager iom(2, "condition-notify-cancel", false, bronx_test::schedulerMode());
    FiberMutex mutex;
    FiberCondition condition;
    std::atomic<int> fd{-1}, done{0};
    std::atomic<bool> cancelledRead{false}, release{false};
    observe = [&](int value, detail::FiberWaitStage stage) {
        if (stage == detail::FiberWaitStage::BeforeWait) {
            int unset = -1;
            fd.compare_exchange_strong(unset, value);
        } else { cancelledRead = true; release.wait(false); }
    };
    detail::SetFiberWaitObserverForTest(observer);
    for (int i = 0; i < 2; ++i) {
        iom.post([&] {
            FiberMutex::Lock lock(mutex);
            try { condition.wait(lock); ++done; }
            catch (...) { TEST_FAIL("committed condition notification lost to cancellation"); }
        });
        await([&] { return fd >= 0 && iom.getPendingEventCount() == size_t(i + 1); }, "condition contender not armed");
    }
    require(iom.abortAll(fd), "condition race abort failed");
    await([&] { return cancelledRead.load(); }, "condition cancel not observed");
    condition.notify_one();
    release = true;
    release.notify_all();
    await([&] { return done == 1; }, "condition notification did not win");
    condition.notify_one();
    iom.stop();
    detail::SetFiberWaitObserverForTest(nullptr);
    TEST_CHECK_EQ(done.load(), 2);
}

static void cancelled_contender() {
    BxIoManager iom(2, "cancel-first", false, bronx_test::schedulerMode());
    FiberMutex mutex;
    std::atomic<int> fd{-1};
    observe = [&](int value, detail::FiberWaitStage stage) {
        if (stage == detail::FiberWaitStage::BeforeWait) fd = value;
    };
    detail::SetFiberWaitObserverForTest(observer);
    mutex.lock();
    std::atomic<bool> cancelled{false}, acquired{false};
    iom.post([&] {
        try { FiberMutex::Lock lock(mutex); TEST_FAIL("cancelled contender acquired mutex"); }
        catch (const std::system_error& e) { require(e.code().value() == ECANCELED, "wrong cancellation error"); cancelled = true; }
    });
    await([&] { return fd >= 0 && iom.getPendingEventCount() == 1; }, "cancel-first waiter not armed");
    require(iom.abortAll(fd), "contender abort failed");
    await([&] { return cancelled.load(); }, "contender not cancelled");
    iom.post([&] { FiberMutex::Lock lock(mutex); acquired = true; });
    await([&] { return iom.getPendingEventCount() == 1; }, "next contender not blocked");
    mutex.unlock();
    iom.stop();
    detail::SetFiberWaitObserverForTest(nullptr);
    TEST_CHECK(acquired.load());
}

int main(int argc, char** argv) {
    const Case cases[]{{"migration", held_migration}, {"timing", condition_timing},
        {"handoff", cancel_handoff}, {"condition-cancel", cancel_condition},
        {"cancel-first", cancelled_contender}, {"condition-race", condition_notify_cancel}};
    return run(argc, argv, cases);
}
