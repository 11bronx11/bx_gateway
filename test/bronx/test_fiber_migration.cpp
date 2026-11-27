#include "scheduler_test_mode.h"
#include "fiber.h"
#include "fd_context.h"
#include "reactor.h"
#include "test_util.h"
#include "util.h"
#include "stack_test_util.h"

#include <array>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <memory>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

namespace {

bool test_thread_handoff() {
    constexpr int switches = 2000;
    const auto alive = bronx::BxFiber::AliveCount();
    std::barrier gate(2);
    std::array<bool, 2> roots_ok{true, true};
    int steps = 0;
    bool current_ok = true;
    bool stack_ok = true;
    stack_test::Probe probe;
    bronx::BxFiber::ptr fiber;
    fiber = std::make_shared<bronx::BxFiber>([&] {
        const void* base = fiber->getStackBase();
        const size_t size = fiber->getStackSize();
        const uintptr_t top = reinterpret_cast<uintptr_t>(base) + size;
        stack_test::deepStack(96, probe, [&] {
            volatile uint64_t marker = 0x12345678;
            const uintptr_t address = reinterpret_cast<uintptr_t>(&marker);
            for(int i = 0; i < switches; ++i) {
                current_ok &= bronx::BxFiber::Current().get() == fiber.get();
                stack_ok &= fiber->getStackBase() == base && fiber->getStackSize() == size;
                stack_ok &= reinterpret_cast<uintptr_t>(&marker) == address;
                stack_ok &= marker == 0x12345678;
                stack_ok &= address >= reinterpret_cast<uintptr_t>(base) && address < top;
                ++steps;
                if(i + 1 < switches) {
                    fiber->yield();
                }
            }
        });
    });

    // Both roots remain alive; barriers make each migration and TLS check ordered.
    auto worker = [&](int index) {
        auto root = bronx::BxFiber::Current();
        for(int i = 0; i < switches; ++i) {
            if(i % 2 == index) {
                fiber->resume();
            }
            gate.arrive_and_wait();
            roots_ok[index] &= bronx::BxFiber::Current().get() == root.get();
            gate.arrive_and_wait();
            if(!roots_ok[0] || !roots_ok[1]) {
                break;
            }
        }
    };
    std::thread first(worker, 0);
    std::thread second(worker, 1);
    first.join();
    second.join();

    TEST_CHECK(roots_ok[0]);
    TEST_CHECK(roots_ok[1]);
    TEST_CHECK(current_ok);
    TEST_CHECK(stack_ok);
    TEST_CHECK(probe.intact && probe.descending);
    TEST_CHECK(probe.touched >= 384 * 1024);
    TEST_CHECK(probe.high - probe.low > 128 * 1024);
    TEST_CHECK_EQ(steps, switches);
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
    const void* base = fiber->getStackBase();
    const size_t size = fiber->getStackSize();
    const auto before_release = bronx::BxStackAllocator::Stats();
    bool reused = false;
    // Destroy on a third worker, then reuse the same fixed mapping there.
    std::thread destroyer([owned = std::move(fiber), base, size, &reused]() mutable {
        owned.reset();
        stack_test::Stack stack(size);
        reused = stack.base == base;
    });
    destroyer.join();
    const auto after_release = bronx::BxStackAllocator::Stats();
    TEST_CHECK(reused);
    TEST_CHECK_EQ(after_release.reuses - before_release.reuses, uint64_t(1));
    TEST_CHECK_EQ(after_release.mmaps - before_release.mmaps, uint64_t(0));
    TEST_CHECK_EQ(after_release.munmaps - before_release.munmaps, uint64_t(1));
    TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);
    return roots_ok[0] && roots_ok[1];
}

void test_early_wakeup() {
    constexpr int tasks = 32;
    constexpr int rounds = 1000;
    std::atomic<int> done{0};
    std::atomic<int> errors{0};
    const auto alive = bronx::BxFiber::AliveCount();
    {
        bronx::BxIoManager iom(4, "", false, bronx_test::schedulerMode());
        for(int i = 0; i < tasks; ++i) {
            iom.post([&] {
                auto self = bronx::BxFiber::Current();
                for(int j = 0; j < rounds; ++j) {
                    // Publish while ACTIVE to exercise the wakeup-before-yield window.
                    iom.post(self);
                    self->yield();
                    if(bronx::BxFiber::Current().get() != self.get()) {
                        ++errors;
                    }
                    usleep(0);
                    if(bronx::BxFiber::Current().get() != self.get()) {
                        ++errors;
                    }
                }
                ++done;
            });
        }
    }
    TEST_CHECK_EQ(done.load(), tasks);
    TEST_CHECK_EQ(errors.load(), 0);
    TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);
}

void test_duplicate_dispatch() {
    constexpr int tasks = 64;
    std::array<std::atomic<int>, tasks> calls{};
    const auto alive = bronx::BxFiber::AliveCount();
    {
        bronx::BxScheduler scheduler(4, "", bronx_test::schedulerMode());
        for(int i = 0; i < tasks; ++i) {
            auto fiber = std::make_shared<bronx::BxFiber>([&, i] {
                ++calls[i];
                for(int j = 0; j < 100; ++j) {
                    std::this_thread::yield();
                }
            });
            for(int j = 0; j < 8; ++j) {
                scheduler.post(fiber);
            }
        }
        scheduler.start();
        scheduler.stop();
    }
    bool exactly_once = true;
    for(const auto& count : calls) {
        exactly_once &= count.load() == 1;
    }
    TEST_CHECK(exactly_once);
    TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);
}

void test_cancel_after_migration() {
    int sockets[2];
    const int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sockets);
    TEST_CHECK_EQ(rc, 0);
    if(rc != 0) return;
    auto ctx = bronx::FdMgr::GetInstance()->get(sockets[0], true);
    std::array<int, 2> workers{};
    std::atomic<bool> entered{false};
    int result = 0;
    int error = 0;
    int resumed_on = 0;
    std::barrier ready(3);
    {
        bronx::BxIoManager iom(2, "", false, bronx_test::schedulerMode());
        for(int i = 0; i < 2; ++i) {
            iom.post([&, i] {
                workers[i] = bronx::GetThreadId();
                ready.arrive_and_wait();
            });
        }
        ready.arrive_and_wait();
        auto fiber = std::make_shared<bronx::BxFiber>([&] {
            char byte;
            entered = true;
            result = recv(sockets[0], &byte, 1, 0);
            error = errno;
            resumed_on = bronx::GetThreadId();
        });
        iom.post(fiber, workers[0]);
        const auto deadline = bronx_test::now_ms() + 3000;
        bool parked = false;
        while(bronx_test::now_ms() < deadline) {
            parked = entered.load() && fiber->getState() == bronx::BxFiber::SUSPENDED;
            if(parked) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        TEST_CHECK(parked);
        if(parked) {
            // Detach the real wait, then deliver cancellation on the other worker.
            const bool dropped = iom.dropEvent(sockets[0], bronx::BxIoManager::EV_IN);
            TEST_CHECK(dropped);
            if(dropped) {
                ctx->bumpCancelGen(false);
                iom.post(fiber, workers[1]);
            } else {
                iom.abortAll(sockets[0]);
            }
        } else {
            iom.abortAll(sockets[0]);
        }
    }
    TEST_CHECK_EQ(result, -1);
    TEST_CHECK_EQ(error, ECANCELED);
    TEST_CHECK_EQ(resumed_on, workers[1]);
    bronx::FdMgr::GetInstance()->del(sockets[0]);
    close(sockets[0]);
    close(sockets[1]);
}

} // namespace

int main() {
    const int status = stack_test::runChild([] {
        if(test_thread_handoff()) {
            test_early_wakeup();
            test_duplicate_dispatch();
            test_cancel_after_migration();
        }
        return TEST_SUMMARY();
    });
    return stack_test::exited(status) ? 0 : 1;
}
