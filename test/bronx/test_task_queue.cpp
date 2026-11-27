#include "lifecycle_test_util.h"
#include "task_queue.h"

using namespace bronx;
using namespace lifecycle_test;

static void ordinary_join() {
    BxIoManager iom(1, "ordinary-join", false, bronx_test::schedulerMode());
    auto scope = iom.createTaskScope();
    auto queue = scope->createQueue(1, 1);
    await([&] { return iom.getPendingEventCount() == 1; }, "consumer did not park");
    std::atomic<bool> entered{false}, done{false};
    auto waiter = std::make_shared<BxFiber>([&] {
        entered = true;
        require(queue->join(), "ordinary fiber mistaken for its queue consumer");
        done = true;
    });
    iom.post(waiter);
    await([&] { return entered && waiter->getState() == BxFiber::SUSPENDED; }, "join did not suspend");
    require(!done, "join returned before consumer exit");
    iom.post([&] { scope->requestClose(); });
    await([&] { return done.load(); }, "ordinary join was never resumed");
    iom.stop();
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void join_wakeup() {
    BxIoManager iom(2, "join-wakeup", false, bronx_test::schedulerMode());
    const auto ids = workers(iom);
    auto scope = iom.createTaskScope();
    auto queue = scope->createQueue(1, 1);
    std::atomic<int> origin{0};
    BxFiber::ptr consumer;
    queue->submit([&] {
        consumer = BxFiber::Current();
        origin = GetThreadId();
        BxFiber::yieldToSched();
    });
    await([&] { return origin && consumer->getState() == BxFiber::SUSPENDED; }, "task did not suspend");
    std::atomic<bool> entered{false}, done{false};
    auto waiter = std::make_shared<BxFiber>([&] {
        entered = true;
        require(queue->join(), "unrelated worker join rejected");
        done = true;
    });
    iom.post(waiter, origin == ids[0] ? ids[1] : ids[0]);
    await([&] { return entered && waiter->getState() == BxFiber::SUSPENDED; }, "join did not park");
    iom.post([&] { scope->requestClose(); iom.post(consumer); });
    await([&] { return queue->completed() == 1; }, "consumer did not finish");
    await([&] { return done.load(); }, "join has no completion wakeup");
    iom.stop();
    TEST_CHECK_EQ(queue->accepted(), queue->completed());
}

static void self_join() {
    BxIoManager iom(2, "self-join", false, bronx_test::schedulerMode());
    const auto ids = workers(iom);
    auto scope = iom.createTaskScope();
    auto other = scope->createQueue(1, 1);
    auto queue = scope->createQueue(1, 1);
    std::atomic<bool> done{false};
    queue->submit([&] {
        require(!queue->join(), "self join was accepted");
        require(!scope->join(), "scope self join was accepted or blocked on another queue");
        migrate(iom, GetThreadId() == ids[0] ? ids[1] : ids[0]);
        require(!queue->join(), "migrated consumer self join was accepted");
        require(!scope->join(), "migrated scope self join was accepted");
        done = true;
    });
    await([&] { return done.load(); }, "self join did not return");
    iom.stop();
    TEST_CHECK_EQ(queue->completed(), size_t(1));
}

static void multiple_joiners() {
    BxIoManager iom(2, "many-joins", false, bronx_test::schedulerMode());
    const auto ids = workers(iom);
    auto scope = iom.createTaskScope();
    auto queue = scope->createQueue(4, 2);
    BxFiberQueue<int> gate(1);
    std::atomic<int> tasks{0}, entered{0}, done{0};
    for (int i = 0; i < 2; ++i) queue->submit([&] { ++tasks; int value; gate.pop(value); });
    await([&] { return tasks == 2; }, "consumers did not enter");
    std::vector<BxFiber::ptr> waiters;
    for (int i = 0; i < 8; ++i) {
        auto fiber = std::make_shared<BxFiber>([&, i] {
            if (i == 0) migrate(iom, GetThreadId() == ids[0] ? ids[1] : ids[0]);
            ++entered;
            require(i % 2 ? queue->join() : scope->join(), "external join rejected");
            ++done;
        });
        waiters.push_back(fiber);
        iom.post(fiber);
    }
    await([&] {
        if (entered != 8) return false;
        for (auto& fiber : waiters) if (fiber->getState() != BxFiber::SUSPENDED) return false;
        return true;
    }, "multiple joiners did not park");
    std::thread threadWaiter([&] { require(scope->join(), "thread join rejected"); ++done; });
    iom.post([&] { scope->requestClose(); gate.close(); });
    await([&] { return done == 9; }, "joiners were not all resumed");
    threadWaiter.join();
    iom.stop();
    TEST_CHECK_EQ(queue->completed(), size_t(2));
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void thread_submit() {
    BxIoManager iom(4, "thread-submit", false, bronx_test::schedulerMode());
    auto scope = iom.createTaskScope();
    auto queue = scope->createQueue(8, 4);
    constexpr int total = 4000;
    std::array<std::atomic<int>, total> calls{};
    const auto deadline = bronx_test::now_ms() + 3000;
    for (int i = 0; i < total; ++i) {
        while (!queue->trySubmit([&, i] { ++calls[i]; })) {
            require(bronx_test::now_ms() < deadline, "thread submissions did not drain");
            std::this_thread::yield();
        }
    }
    scope->requestClose();
    require(scope->join(), "thread scope join rejected");
    iom.stop();
    for (auto& count : calls) TEST_CHECK_EQ(count.load(), 1);
    TEST_CHECK_EQ(queue->accepted(), size_t(total));
    TEST_CHECK_EQ(queue->completed(), size_t(total));
}

static std::atomic<int> joinFd{-1};
static void observe_join(int fd, detail::FiberWaitStage stage) {
    if (stage == detail::FiberWaitStage::BeforeWait) joinFd = fd;
}

static void cancel_join() {
    BxIoManager iom(1, "cancel-join", false, bronx_test::schedulerMode());
    auto scope = iom.createTaskScope();
    auto queue = scope->createQueue(1, 1);
    await([&] { return iom.getPendingEventCount() == 1; }, "consumer not parked");
    detail::SetFiberWaitObserverForTest(observe_join);
    std::atomic<bool> cancelled{false}, joined{false};
    iom.post([&] {
        try { queue->join(); TEST_FAIL("cancelled join succeeded"); }
        catch (const std::system_error& e) { require(e.code().value() == ECANCELED, "wrong join error"); cancelled = true; }
        require(queue->join(), "join after cancellation rejected");
        joined = true;
    });
    await([&] { return joinFd >= 0 && iom.getPendingEventCount() == 2; }, "join not armed");
    const int firstFd = joinFd;
    require(iom.abortAll(firstFd), "join cancellation failed");
    await([&] { return cancelled && iom.getPendingEventCount() == 2; }, "join did not register again");
    scope->requestClose();
    iom.stop();
    detail::SetFiberWaitObserverForTest(nullptr);
    TEST_CHECK(joined.load());
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
    TEST_CHECK(!FdMgr::GetInstance()->get(firstFd));
}

int main(int argc, char** argv) {
    const Case cases[]{{"ordinary", ordinary_join}, {"wakeup", join_wakeup},
                       {"self", self_join}, {"many", multiple_joiners},
                       {"thread-submit", thread_submit}, {"cancel", cancel_join}};
    return run(argc, argv, cases);
}
