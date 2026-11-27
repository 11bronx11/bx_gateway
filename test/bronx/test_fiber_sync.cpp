#include "scheduler_test_mode.h"
#include "fiber_sync.h"
#include "fiber_queue.h"
#include "task_queue.h"
#include "test_util.h"
#include <atomic>
#include <chrono>
#include <thread>

using namespace bronx;

static void test_lock_condition() {
    BxIoManager iom(2, "sync-test", false, bronx_test::schedulerMode());
    FiberMutex mutex;
    FiberCondition condition;
    int value = 0;
    std::atomic<int> order{0};
    iom.post([&] { FiberMutex::Lock lock(mutex); condition.wait(lock, [&]{ return value == 1; }); TEST_CHECK_EQ(++order, 2); });
    iom.post([&] { FiberMutex::Lock lock(mutex); value = 1; condition.notify_one(); TEST_CHECK_EQ(++order, 1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    TEST_CHECK_EQ(order.load(), 2);
}

static void test_queue() {
    BxIoManager iom(2, "queue-test", false, bronx_test::schedulerMode());
    BxFiberQueue<int> queue(2);
    std::atomic<int> sum{0};
    iom.post([&] { for (int i=0;i<20;++i) TEST_CHECK(queue.push(i)); queue.close(); });
    iom.post([&] { int value=0; while(queue.pop(value)) sum += value; });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    TEST_CHECK_EQ(sum.load(), 190);
    TEST_CHECK(!queue.try_push(1));
}

static void test_task_queue() {
    BxIoManager iom(2, "task-test", false, bronx_test::schedulerMode());
    auto scope = iom.createTaskScope();
    auto queue = scope->createQueue(8, 2);
    TEST_CHECK(queue != nullptr);
    std::atomic<int> done{0};
    TEST_CHECK(queue->submit([&]{ ++done; }));
    TEST_CHECK(queue->submit([&]{ throw std::runtime_error("expected"); }));
    TEST_CHECK(queue->submit([&]{ ++done; }));
    scope->requestClose();
    queue->join();
    TEST_CHECK_EQ(done.load(), 2);
    TEST_CHECK_EQ(queue->accepted(), 3);
    TEST_CHECK_EQ(queue->completed(), 3);
    TEST_CHECK(!queue->handle().submit([]{}));
}

static void test_automatic_scope_close() {
    std::atomic<int> done{0};
    std::shared_ptr<TaskQueue> queue;
    {
        BxIoManager iom(2, "scope-stop-test", false, bronx_test::schedulerMode());
        auto scope = iom.createTaskScope();
        queue = scope->createQueue(4, 1);
        TEST_CHECK(queue && queue->submit([&]{ ++done; }));
    }
    TEST_CHECK_EQ(done.load(), 1);
    TEST_CHECK(queue->closed());
    TEST_CHECK(!queue->handle().submit([]{}));
}

int main() { test_lock_condition(); test_queue(); test_task_queue(); test_automatic_scope_close(); return TEST_SUMMARY(); }
