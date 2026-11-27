#include "lifecycle_test_util.h"
#include "fiber_queue.h"

using namespace bronx;
using namespace lifecycle_test;

static void mpmc(size_t capacity) {
    BxIoManager iom(4, "mpmc", false, bronx_test::schedulerMode());
    BxFiberQueue<std::unique_ptr<int>> queue(capacity);
    constexpr int producers = 4, perProducer = 500, total = producers * perProducer;
    std::array<std::atomic<int>, total> seen{};
    std::atomic<int> finished{0}, consumed{0};
    for (int c = 0; c < 4; ++c) iom.post([&] {
        std::unique_ptr<int> item;
        while (queue.pop(item)) {
            require(item && *item >= 0 && *item < total, "invalid queue payload");
            ++seen[*item];
            ++consumed;
        }
    });
    for (int p = 0; p < producers; ++p) iom.post([&, p] {
        for (int i = 0; i < perProducer; ++i)
            require(queue.push(std::make_unique<int>(p * perProducer + i)), "open queue rejected item");
        if (++finished == producers) queue.close();
    });
    iom.stop();
    TEST_CHECK_EQ(consumed.load(), total);
    for (auto& count : seen) TEST_CHECK_EQ(count.load(), 1);
    TEST_CHECK_EQ(queue.size(), size_t(0));
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void close_producers() {
    BxIoManager iom(2, "close-producers", false, bronx_test::schedulerMode());
    BxFiberQueue<std::shared_ptr<int>> queue(1);
    require(queue.push(std::make_shared<int>(42)), "initial push failed");
    std::array<std::weak_ptr<int>, 8> resources;
    std::atomic<int> rejected{0};
    for (int i = 0; i < 8; ++i) {
        auto item = std::make_shared<int>(i);
        resources[i] = item;
        iom.post([&, item = std::move(item)]() mutable {
            require(queue.push_result(std::move(item)) == FiberQueueResult::Closed, "blocked producer not closed");
            ++rejected;
        });
    }
    await([&] { return iom.getPendingEventCount() == 8; }, "full queue producers did not block");
    iom.post([&] { queue.close(); queue.close(); });
    iom.stop();
    TEST_CHECK_EQ(rejected.load(), 8);
    for (auto& resource : resources) TEST_CHECK(resource.expired());
    std::shared_ptr<int> value;
    require(queue.pop(value) && *value == 42, "close discarded accepted item");
    require(queue.pop_result(value) == FiberQueueResult::Closed, "drained queue not closed");
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void close_consumers() {
    BxIoManager iom(2, "close-consumers", false, bronx_test::schedulerMode());
    BxFiberQueue<int> queue(1);
    std::atomic<int> closed{0};
    for (int i = 0; i < 8; ++i) iom.post([&] {
        int value = -1;
        require(queue.pop_result(value) == FiberQueueResult::Closed, "blocked consumer not closed");
        require(value == -1, "closed pop changed output");
        ++closed;
    });
    await([&] { return iom.getPendingEventCount() == 8; }, "empty queue consumers did not block");
    iom.post([&] { queue.close(); });
    iom.stop();
    TEST_CHECK_EQ(closed.load(), 8);
    TEST_CHECK(!queue.try_push(3));
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static void thread_access() {
    BxIoManager iom(4, "thread-queue", false, bronx_test::schedulerMode());
    BxFiberQueue<int> queue(1);
    constexpr int total = 4000;
    std::array<std::atomic<int>, total> seen{};
    for (int i = 0; i < 4; ++i) iom.post([&] {
        int value;
        while (queue.pop(value)) {
            require(value >= 0 && value < total, "invalid thread queue item");
            ++seen[value];
        }
    });
    const auto deadline = bronx_test::now_ms() + 3000;
    for (int i = 0; i < total; ++i) {
        while (!queue.try_push(i)) {
            require(bronx_test::now_ms() < deadline, "thread queue stuck");
            std::this_thread::yield();
        }
        require(!queue.closed() && queue.size() <= 1, "invalid concurrent queue state");
    }
    queue.close();
    iom.stop();
    for (auto& count : seen) TEST_CHECK_EQ(count.load(), 1);
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

int main(int argc, char** argv) {
    const Case cases[]{{"capacity-one", [] { mpmc(1); }}, {"mpmc", [] { mpmc(7); }},
        {"close-producers", close_producers}, {"close-consumers", close_consumers},
        {"thread-access", thread_access}};
    return run(argc, argv, cases);
}
