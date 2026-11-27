#include "lifecycle_test_util.h"
#include "fiber_sync.h"
#include <array>
#include <cstring>

using namespace bronx;
using namespace lifecycle_test;

namespace {
volatile size_t overflowIndex = 17;
volatile int signedMaximum = 2147483647;
__attribute__((noinline, no_sanitize("undefined"))) void overflow(size_t index) {
    volatile char bytes[16]{};
    bytes[index] = 42;
}

char* escaped = nullptr;
[[gnu::noinline]] void escape_stack() {
    volatile char bytes[64]{};
    escaped = const_cast<char*>(bytes);
}

int raceValue = 0;
void race_probe() {
    std::barrier gate(2);
    auto run = [&] {
        auto fiber = std::make_shared<BxFiber>([&] {
            gate.arrive_and_wait();
            for (int i = 0; i < 10000; ++i) {
                ++raceValue;
                asm volatile("" : : : "memory");
            }
        });
        fiber->resume();
    };
    std::thread first(run), second(run);
    first.join();
    second.join();
}

void clean_probe() {
    BxFiber::Current();
    const auto alive = BxFiber::AliveCount();
    {
        BxIoManager iom(2, "sanitizer", false, bronx_test::schedulerMode());
        const auto ids = workers(iom);
        FiberMutex mutex;
        int guarded = 0;
        std::atomic<int> done{0};
        for (int i = 0; i < 4; ++i) {
            iom.post([&] {
                std::array<int, 128> values;
                values.fill(123);
                for (int step = 0; step < 40; ++step) {
                    FiberMutex::Lock lock(mutex);
                    ++guarded;
                    migrate(iom, ids[step % 2]);
                    require(values.front() == 123 && values.back() == 123, "migrated stack damaged");
                }
                ++done;
            });
        }
        await([&] { return done == 4; }, "sanitizer migration did not finish");
        iom.stop();
        TEST_CHECK_EQ(guarded, 160);
    }
    for (int i = 0; i < 30; ++i) {
        int step = 0;
        auto fiber = std::make_shared<BxFiber>([&] {
            auto nested = std::make_shared<BxFiber>([&] { ++step; });
            nested->resume();
            BxFiber::yieldToSched();
            ++step;
        });
        fiber->resume();
        bool rejected = false;
        try { fiber->reset([] {}); }
        catch (const std::logic_error&) { rejected = true; }
        TEST_CHECK(rejected);
        fiber->resume();
        fiber->reset([&] { ++step; throw std::runtime_error("sanitizer unwind probe"); });
        fiber->resume();
        TEST_CHECK_EQ(step, 3);
    }
    TEST_CHECK_EQ(BxFiber::AliveCount(), alive);
}
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "tsan-race") == 0) {
        race_probe();
        return 0;
    }
    if (argc > 1) {
        auto fiber = std::make_shared<BxFiber>([&] {
            if (std::strcmp(argv[1], "ubsan-overflow") == 0) {
                volatile int result = signedMaximum + 1;
                (void)result;
            }
            else if (std::strcmp(argv[1], "asan-overflow") == 0) overflow(overflowIndex);
            else if (std::strcmp(argv[1], "asan-io-overflow") == 0) {
                int fds[2];
                require(::pipe(fds) == 0, "probe pipe");
                require(::write(fds[1], "12345678", 8) == 8, "probe write");
                char bytes[4];
                // Exercise the public Hook/interceptor chain without a fortified inline call.
                auto* volatile readFunction = &::read;
                require(readFunction(fds[0], bytes, 8) == 8, "probe read");
                ::close(fds[0]);
                ::close(fds[1]);
            }
            else if (std::strcmp(argv[1], "asan-uar") == 0) {
                escape_stack();
                BxFiber::yieldToSched();
                *static_cast<volatile char*>(escaped) = 1;
            } else std::abort();
        });
        fiber->resume();
        if (fiber->getState() != BxFiber::FINISHED) fiber->resume();
        return 0;
    }
    clean_probe();
    return TEST_SUMMARY();
}
