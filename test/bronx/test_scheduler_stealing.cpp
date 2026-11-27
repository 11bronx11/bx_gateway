#include "reactor.h"
#include "fd_context.h"
#include "task_queue.h"
#include "scheduler_test_mode.h"
#include "stack_test_util.h"
#include "test_util.h"
#include "util.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include <sys/socket.h>

namespace {
using Clock = std::chrono::steady_clock;
using Mode = bronx::BxScheduler::Mode;

void require(bool value, const char* message) {
    if (!value) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::abort();
    }
}
template<class Predicate>
void await(Predicate predicate, const char* message) {
    const auto deadline = Clock::now() + std::chrono::seconds(1);
    while (!predicate()) {
        require(Clock::now() < deadline, message);
        std::this_thread::yield();
    }
}

std::vector<int> rendezvous(bronx::BxIoManager& iom) {
    std::mutex mutex;
    std::condition_variable cv;
    std::set<int> ids;
    bool release = false;
    const auto deadline = Clock::now() + std::chrono::seconds(1);
    for (size_t n = 0; n < iom.getThreadCount(); ++n) {
        require(iom.post([&] {
            std::unique_lock lock(mutex);
            ids.insert(bronx::GetThreadId());
            cv.notify_all();
            require(cv.wait_until(lock, deadline, [&] { return release; }), "worker rendezvous release");
        }), "rendezvous post");
    }
    {
        std::unique_lock lock(mutex);
        require(cv.wait_until(lock, deadline, [&] { return ids.size() == iom.getThreadCount(); }),
                "worker rendezvous arrival");
        release = true;
    }
    cv.notify_all();
    await([&] { return iom.getActiveThreadCount() == 0; }, "rendezvous callbacks exit");
    return {ids.begin(), ids.end()};
}

void test_single_fifo(Mode mode) {
    bronx::BxScheduler scheduler(1, "single-fifo", mode);
    std::vector<int> order;
    require(scheduler.post([&] {
        order.push_back(0);
        scheduler.post([&] { order.push_back(3); });
    }), "pre-start post");
    std::vector<std::function<void()>> batch;
    for (int n = 1; n < 3; ++n) batch.push_back([&, n] { order.push_back(n); });
    require(scheduler.post(batch.begin(), batch.end()), "pre-start batch");
    TEST_CHECK(!batch[0] && !batch[1]);
    TEST_CHECK_EQ(scheduler.getTaskCount(), size_t(3));
    std::function<void()> rejected = [] {};
    TEST_CHECK(!scheduler.post(&rejected, 0));
    TEST_CHECK(bool(rejected));
    scheduler.start();
    scheduler.stop();
    TEST_CHECK((order == std::vector<int>{0, 1, 2, 3}));
    TEST_CHECK(!scheduler.post(&rejected));
    TEST_CHECK(bool(rejected));
    TEST_CHECK(!scheduler.post(batch.begin(), batch.end()));
    TEST_CHECK_EQ(scheduler.getTaskCount(), size_t(0));
    scheduler.stop();
}

void test_steal_and_pin() {
    bronx::BxIoManager iom(4, "steal-pin", false, Mode::WorkStealing);
    const auto ids = rendezvous(iom);
    constexpr size_t count = 1024;
    std::array<std::atomic<int>, count> calls{};
    std::atomic<size_t> done{0};
    std::atomic<int> pinned{0};
    std::atomic<bool> wrong{false}, release{false}, posted{false};
    require(iom.post([&] {
        for (size_t n = 0; n < count; ++n) {
            iom.post([&, n] { ++calls[n]; ++done; });
            if (n < 64) iom.post([&] {
                if (bronx::GetThreadId() != ids[0]) wrong = true;
                ++pinned;
            }, ids[0]);
        }
        posted = true;
        await([&] { return release.load(); }, "release occupied owner");
    }, ids[0]), "post owner");
    await([&] { return posted.load() && done == count; }, "thieves execute owner backlog");
    TEST_CHECK_EQ(pinned.load(), 0);
    TEST_CHECK(iom.getQueueStats().stolen >= count);
    release = true;
    iom.stop();
    TEST_CHECK_EQ(pinned.load(), 64);
    TEST_CHECK(!wrong.load());
    bool once = true;
    for (const auto& call : calls) once &= call == 1;
    TEST_CHECK(once);
    TEST_CHECK_EQ(iom.getTaskCount(), size_t(0));
    std::printf("STEAL stolen=%lu attempts=%lu\n",
                iom.getQueueStats().stolen, iom.getQueueStats().stealAttempts);
}

void test_fairness(Mode mode) {
    bronx::BxIoManager iom(4, "fairness", false, mode);
    const auto ids = rendezvous(iom);
    struct State { size_t step = 0, lastStart = 0, done = 0; };
    std::array<State, 4> states{};
    for (size_t i = 0; i < ids.size(); ++i) {
        iom.post([&, i] {
            for (size_t n = 0; n < 32; ++n) iom.post([&, i] {
                states[i].lastStart = states[i].step;
                ++states[i].done;
            }, ids[i]);
            auto self = bronx::BxFiber::Current();
            for (size_t n = 0; n < 8192; ++n) {
                iom.post(self, ids[i]);
                self->yield();
                ++states[i].step;
            }
        }, ids[i]);
    }
    iom.stop();
    size_t maxStart = 0;
    for (const auto& state : states) {
        TEST_CHECK_EQ(state.done, size_t(32));
        TEST_CHECK_EQ(state.step, size_t(8192));
        maxStart = std::max(maxStart, state.lastStart);
    }
    TEST_CHECK_EQ(maxStart, size_t(0));
    std::printf("FAIRNESS max_start_step=%zu\n", maxStart);
}

void test_stolen_continuation() {
    bronx::BxIoManager iom(2, "stolen-continuation", false, Mode::WorkStealing);
    const auto ids = rendezvous(iom);
    std::atomic<bool> release{false}, done{false};
    std::atomic<int> resumed{0};
    iom.post([&] {
        auto self = bronx::BxFiber::Current();
        iom.post([&] { await([&] { return release.load(); }, "release migration owner"); }, ids[0]);
        iom.post(self);
        self->yield();
        resumed = bronx::GetThreadId();
        release = true;
        done = true;
    }, ids[0]);
    await([&] { return done.load(); }, "stolen continuation resumes");
    iom.stop();
    TEST_CHECK_EQ(resumed.load(), ids[1]);
    TEST_CHECK(iom.getQueueStats().stolen > 0);
}

void test_external_fairness(Mode mode) {
    bronx::BxIoManager iom(4, "external-fairness", false, mode);
    const auto ids = rendezvous(iom);
    std::atomic<int> started{0}, done{0};
    std::atomic<bool> observed{false};
    for (int id : ids) iom.post([&, id] {
        auto self = bronx::BxFiber::Current();
        ++started;
        while (!observed.load()) {
            iom.post(self, id);
            self->yield();
        }
        ++done;
    }, id);
    await([&] { return started == 4; }, "start continuous local work");
    iom.post([&] { observed = true; });
    await([&] { return observed.load() && done == 4; }, "external injection is not starved");
    iom.stop();
    TEST_CHECK(observed.load());
}

void test_producers(Mode mode) {
    constexpr size_t producers = 4, perProducer = 4096;
    std::array<std::atomic<int>, producers * perProducer> calls{};
    bronx::BxIoManager iom(4, "injection", false, mode);
    std::atomic<bool> sampling{true}, countsOK{true};
    std::thread sampler([&] {
        while (sampling.load()) {
            if (iom.getTaskCount() > calls.size()) countsOK = false;
            std::this_thread::yield();
        }
    });
    std::vector<std::thread> threads;
    for (size_t p = 0; p < producers; ++p) threads.emplace_back([&, p] {
        for (size_t n = 0; n < perProducer / 2; ++n)
            require(iom.post([&, p, n] { ++calls[p * perProducer + n]; }), "single injection");
        for (size_t start = perProducer / 2; start < perProducer; start += 64) {
            std::vector<std::function<void()>> batch;
            for (size_t n = start; n < start + 64; ++n)
                batch.push_back([&, p, n] { ++calls[p * perProducer + n]; });
            require(iom.post(batch.begin(), batch.end()), "batch injection");
            for (const auto& cb : batch) require(!cb, "batch ownership transfer");
        }
    });
    for (auto& thread : threads) thread.join();
    iom.stop();
    sampling = false;
    sampler.join();
    bool once = true;
    for (const auto& call : calls) once &= call == 1;
    TEST_CHECK(once);
    TEST_CHECK(countsOK.load());
    TEST_CHECK_EQ(iom.getTaskCount(), size_t(0));
    TEST_CHECK_EQ(iom.getActiveThreadCount(), size_t(0));
    TEST_CHECK_EQ(iom.getIdleThreadCount(), size_t(0));
}

void test_wakeup(Mode mode) {
    double maximum = 0;
    for (size_t workers : {2, 4}) {
        bronx::BxIoManager iom(workers, "wakeup", false, mode);
        const auto ids = rendezvous(iom);
        for (size_t round = 0; round < 100; ++round) {
            await([&] { return iom.getIdleThreadCount() == workers; }, "all workers idle");
            std::atomic<size_t> done{0};
            const auto begin = Clock::now();
            for (int id : ids) iom.post([&, id] {
                require(bronx::GetThreadId() == id, "pinned wake target");
                ++done;
            }, id);
            await([&] { return done == workers; }, "pinned wake without timer fallback");
            maximum = std::max(maximum,
                std::chrono::duration<double, std::milli>(Clock::now() - begin).count());
        }
        const auto begin = Clock::now();
        iom.stop();
        TEST_CHECK(Clock::now() - begin < std::chrono::seconds(1));
    }
    std::printf("WAKEUP rounds=200 max_ms=%.3f\n", maximum);
}

void test_drain(Mode mode) {
    int sockets[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair");
    bronx::FdMgr::GetInstance()->get(sockets[0], true);
    bronx::BxIoManager iom(4, "drain", false, mode);
    std::atomic<int> consumed{0}, ioDone{0}, timerDone{0}, nested{0};
    auto scope = iom.createTaskScope();
    auto queue = scope->createQueue(128, 3);
    const auto handle = queue->handle();
    std::atomic<bool> submitted{false};
    iom.post([&] {
        for (size_t n = 0; n < 96; ++n)
            require(handle.submit([&] { usleep(1000); ++consumed; }), "queue submit");
        submitted = true;
    });
    await([&] { return submitted.load(); }, "queue producer completes");
    std::atomic<bool> entered{false};
    auto reader = std::make_shared<bronx::BxFiber>([&] {
        char byte;
        entered = true;
        require(recv(sockets[0], &byte, 1, 0) == -1 && bronx::GetFiberErrno() == ECANCELED,
                "cancel during drain");
        iom.post([&] { ++nested; });
        ++ioDone;
    });
    iom.post(reader);
    await([&] { return entered.load() && iom.getPendingEventCount() >= 1 &&
                      reader->getState() == bronx::BxFiber::SUSPENDED; }, "park real I/O");
    iom.addTimer(60, [&] {
        ++timerDone;
        iom.post([&] { usleep(1000); ++nested; });
    });
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(70));
        require(iom.abortAll(sockets[0]), "external cancellation while stop joins");
    });
    const auto begin = Clock::now();
    iom.stop();
    canceller.join();
    TEST_CHECK(Clock::now() - begin < std::chrono::seconds(1));
    TEST_CHECK_EQ(consumed.load(), 96);
    TEST_CHECK_EQ(queue->accepted(), queue->completed());
    TEST_CHECK_EQ(ioDone.load(), 1);
    TEST_CHECK_EQ(timerDone.load(), 1);
    TEST_CHECK_EQ(nested.load(), 2);
    TEST_CHECK(handle.closed());
    TEST_CHECK(!handle.submit([] {}));
    TEST_CHECK_EQ(iom.getTaskCount(), size_t(0));
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
    iom.stop();
    bronx::FdMgr::GetInstance()->del(sockets[0]);
    close(sockets[0]);
    close(sockets[1]);
}

void test_remove_last_wait(Mode mode) {
    bronx::BxIoManager iom(4, "remove-wait", false, mode);
    auto timer = iom.addTimer(60000, [] {});
    int sockets[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "drop socketpair");
    std::atomic<bool> armed{false};
    iom.post([&] {
        require(iom.armEvent(sockets[0], bronx::BxIoManager::EV_IN, [] {}) == 0, "arm callback");
        armed = true;
    });
    await([&] { return armed.load(); }, "callback armed");
    std::atomic<bool> stopped{false};
    std::thread stopper([&] { iom.stop(); stopped = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    TEST_CHECK(!stopped.load());
    require(timer->cancel(), "cancel last timer during stop");
    require(iom.dropEvent(sockets[0], bronx::BxIoManager::EV_IN), "drop last I/O during stop");
    await([&] { return stopped.load(); }, "stop wakes after last wait removed");
    stopper.join();
    close(sockets[0]);
    close(sockets[1]);
    TEST_CHECK_EQ(iom.getTaskCount(), size_t(0));
}

void test_post_stop_race(Mode mode) {
    for (int round = 0; round < 20; ++round) {
        bronx::BxIoManager iom(4, "post-stop", false, mode);
        std::atomic<size_t> accepted{0}, done{0};
        std::atomic<bool> start{false};
        std::thread producer([&] {
            await([&] { return start.load(); }, "start racing producer");
            for (size_t n = 0; n < 1024; ++n)
                if (iom.post([&] { ++done; })) ++accepted;
        });
        start = true;
        iom.stop();
        producer.join();
        TEST_CHECK_EQ(accepted.load(), done.load());
        TEST_CHECK(!iom.post([] {}));
        TEST_CHECK_EQ(iom.getTaskCount(), size_t(0));
    }
}
}

int main() {
    const int status = stack_test::runChild([] {
        const auto mode = bronx_test::schedulerMode();
        std::printf("MODE %s\n", mode == Mode::WorkStealing ? "steal" : "fifo");
        test_single_fifo(mode);
        test_steal_and_pin();
        test_stolen_continuation();
        test_fairness(mode);
        test_external_fairness(mode);
        test_producers(mode);
        test_wakeup(mode);
        test_drain(mode);
        test_remove_last_wait(mode);
        test_post_stop_race(mode);
        return TEST_SUMMARY();
    });
    return stack_test::exited(status) ? 0 : 1;
}
