#include "lifecycle_test_util.h"
#include "task_queue.h"
#include "offload.h"
#include <filesystem>
#include <sys/socket.h>

using namespace bronx;
using namespace lifecycle_test;

static std::atomic<uint64_t> lateFiberId{0};
static std::atomic<int> lateFd{-1};
static void observe(int fd) {
    if (BxFiber::CurrentId() == lateFiberId) lateFd = fd;
}

static void combined_stop() {
    BxFiber::Current();
    const auto alive = BxFiber::AliveCount();
    auto fdCount = [] {
        return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                             std::filesystem::directory_iterator{});
    };
    const auto fds = fdCount();
    auto pool = std::make_shared<BxCpuPool>(BxCpuPool::BxConfig{2});
    auto iom = std::make_unique<BxIoManager>(2, "combined-stop", false, bronx_test::schedulerMode());
    auto scope = iom->createTaskScope();
    auto emptyScope = iom->createTaskScope();
    auto queue = scope->createQueue(1, 1);
    auto empty = emptyScope->createQueue(1, 1);
    auto handle = queue->handle();
    std::atomic<bool> releaseCpu{false}, releaseLate{false};
    std::atomic<bool> cpuStarted{false}, lateStarted{false}, producerDone{false};
    std::atomic<bool> ioCancelled{false}, lateCancelled{false}, joined{false}, stopped{false};
    std::atomic<int> completed{0};
    require(queue->submit([&] {
        const int value = offload([&] {
            cpuStarted = true;
            releaseCpu.wait(false);
            return 42;
        }, pool);
        require(value == 42, "stop damaged offload result");
        ++completed;
    }), "first task rejected");
    await([&] { return cpuStarted.load(); }, "CPU task did not start");
    require(queue->submit([&] { ++completed; }), "queued task rejected");
    auto producer = std::make_shared<BxFiber>([&] {
        require(!handle.submit([] { TEST_FAIL("closed queue executed rejected task"); }), "stop accepted blocked submit");
        producerDone = true;
    });
    iom->post(producer);

    int sockets[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair failed");
    auto ctx = FdMgr::GetInstance()->get(sockets[0], true);
    auto io = std::make_shared<BxFiber>([&] {
        char value;
        require(::recv(sockets[0], &value, 1, 0) == -1 && GetFiberErrno() == ECANCELED,
                "I/O did not return cancellation during stop");
        ioCancelled = true;
    });
    iom->post(io);
    auto lifetime = std::make_shared<int>(73);
    std::weak_ptr<int> weak = lifetime;
    auto late = std::make_shared<BxFiber>([&, lifetime = std::move(lifetime)] {
        lateFiberId = BxFiber::CurrentId();
        try {
            offload([&, lifetime] {
                lateStarted = true;
                releaseLate.wait(false);
                require(*lifetime == 73, "late CPU capture invalid");
                return 1;
            }, pool);
            TEST_FAIL("cancelled offload returned");
        } catch (const std::system_error& e) {
            require(e.code().value() == ECANCELED, "unexpected offload error");
            lateCancelled = true;
        }
    });
    detail::SetOffloadWaitObserverForTest(observe);
    iom->post(late);
    auto joiner = std::make_shared<BxFiber>([&] {
        require(scope->join(), "scope join rejected");
        require(queue->completed() == 2 && completed == 2, "join returned before accepted tasks finished");
        joined = true;
    });
    iom->post(joiner);
    await([&] {
        return lateStarted && lateFd >= 0 && iom->getPendingEventCount() == 6 &&
            producer->getState() == BxFiber::SUSPENDED && io->getState() == BxFiber::SUSPENDED &&
            late->getState() == BxFiber::SUSPENDED && joiner->getState() == BxFiber::SUSPENDED;
    }, "combined waits did not all arm");

    std::thread stopper([&] { iom->stop(); stopped = true; });
    await([&] { return producerDone && queue->closed() && empty->closed(); }, "stop did not close blocked queues");
    require(!stopped && !joined && completed == 0, "stop returned while accepted CPU task was blocked");
    require(iom->abortAll(sockets[0]), "I/O cancellation failed");
    require(iom->abortAll(lateFd), "offload cancellation failed");
    await([&] { return ioCancelled && lateCancelled; }, "stop lost cancelled continuations");
    require(!stopped && !joined, "stop skipped accepted work after cancellation");
    releaseCpu = true;
    releaseCpu.notify_all();
    await([&] { return stopped.load(); }, "stop failed to drain");
    stopper.join();
    TEST_CHECK(joined.load());
    TEST_CHECK_EQ(queue->accepted(), size_t(2));
    TEST_CHECK_EQ(queue->completed(), size_t(2));
    const auto stats = iom->getStats();
    TEST_CHECK_EQ(stats.pendingEvents, size_t(0));
    TEST_CHECK_EQ(stats.scheduledTasks, size_t(0));
    TEST_CHECK_EQ(stats.activeThreads, size_t(0));
    TEST_CHECK(!handle.submit([] {}));
    TEST_CHECK(ctx->getIOManager() == nullptr);
    ::close(sockets[0]);
    ::close(sockets[1]);
    iom.reset();
    queue.reset();
    empty.reset();
    scope.reset();
    emptyScope.reset();
    producer.reset();
    io.reset();
    late.reset();
    joiner.reset();
    require(!weak.expired(), "late CPU task lost capture after reactor destruction");
    releaseLate = true;
    releaseLate.notify_all();
    pool->drain();
    TEST_CHECK_EQ(pool->getStats().active, uint64_t(0));
    TEST_CHECK_EQ(pool->getStats().pending, size_t(0));
    pool.reset();
    detail::SetOffloadWaitObserverForTest(nullptr);
    TEST_CHECK(weak.expired());
    TEST_CHECK(!FdMgr::GetInstance()->get(lateFd));
    TEST_CHECK_EQ(BxFiber::AliveCount(), alive);
    TEST_CHECK_EQ(fdCount(), fds);
}

int main(int argc, char** argv) {
    const Case cases[]{{"combined-stop", combined_stop}};
    return run(argc, argv, cases);
}
