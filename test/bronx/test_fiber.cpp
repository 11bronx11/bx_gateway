#include "fiber.h"
#include "test_util.h"
#include "config.h"
#include "stack_test_util.h"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>
#include <limits>

namespace {

void test_fiber_lifecycle() {
    auto root = bronx::BxFiber::Current();
    const uint64_t alive = bronx::BxFiber::AliveCount();
    int step = 0;

    auto fiber = std::make_shared<bronx::BxFiber>([&step]() {
        step = 1;
        bronx::BxFiber::Current()->yield();
        step = 2;
    });

    fiber->resume();
    TEST_CHECK_EQ(step, 1);
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::SUSPENDED);

    fiber->resume();
    TEST_CHECK_EQ(step, 2);
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);

    fiber->reset([&step]() { step = 3; });
    fiber->resume();
    TEST_CHECK_EQ(step, 3);
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);

    fiber.reset();
    TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);
    TEST_CHECK(bronx::BxFiber::Current().get() == root.get());
}

void test_nested_fibers() {
    auto root = bronx::BxFiber::Current();
    struct State {
        std::vector<int> order;
        bool outer_current_after_inner = false;
    } state;

    bronx::BxFiber::ptr outer;
    outer = std::make_shared<bronx::BxFiber>([&]() {
        state.order.push_back(1);
        TEST_CHECK(bronx::BxFiber::Current().get() == outer.get());

        bronx::BxFiber::ptr inner;
        inner = std::make_shared<bronx::BxFiber>([&]() {
            state.order.push_back(2);
            TEST_CHECK(bronx::BxFiber::Current().get() == inner.get());
            bronx::BxFiber::Current()->yield();
            state.order.push_back(3);
            TEST_CHECK(bronx::BxFiber::Current().get() == inner.get());
        });

        inner->resume();
        state.order.push_back(4);
        state.outer_current_after_inner =
            bronx::BxFiber::Current().get() == outer.get();
        inner->resume();
        state.order.push_back(5);
        TEST_CHECK(inner->getState() == bronx::BxFiber::FINISHED);
    });

    outer->resume();
    TEST_CHECK_EQ(outer->getState(), bronx::BxFiber::FINISHED);
    TEST_CHECK(bronx::BxFiber::Current().get() == root.get());
    TEST_CHECK(state.outer_current_after_inner);
    TEST_CHECK(state.order == std::vector<int>({1, 2, 4, 3, 5}));
}

struct StackMarker {
    int value = 0;
    std::vector<int>* events = nullptr;

    ~StackMarker() {
        events->push_back(3);
    }
};

int bounded_recursion(int depth) {
    volatile int local = depth;
    if (depth == 0) {
        return local;
    }
    return local + bounded_recursion(depth - 1);
}

uintptr_t current_stack_pointer() {
    uintptr_t sp = 0;
#if defined(__aarch64__)
    asm volatile("mov %0, sp" : "=r"(sp));
#elif defined(__x86_64__)
    asm volatile("mov %%rsp, %0" : "=r"(sp));
#endif
    return sp;
}

void test_stack_alignment_and_hold() {
    auto root = bronx::BxFiber::Current();
    const uint64_t alive = bronx::BxFiber::AliveCount();
    std::vector<int> events;
    bool entry_aligned = false;
    bool resumed_aligned = false;
    int before_yield = 0;
    int after_yield = 0;

    auto fiber = std::make_shared<bronx::BxFiber>(
        [&]() {
            StackMarker marker{0x5a5a, &events};
            marker.value = 0x12345678;
            events.push_back(1);
            entry_aligned = (current_stack_pointer() % 16) == 0;
            before_yield = bounded_recursion(32);
            bronx::BxFiber::Current()->yield();
            resumed_aligned = (current_stack_pointer() % 16) == 0;
            TEST_CHECK_EQ(marker.value, 0x12345678);
            after_yield = bounded_recursion(32);
            events.push_back(2);
        },
        64 * 1024);

    fiber->resume();
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::SUSPENDED);
    TEST_CHECK(events == std::vector<int>({1}));

    for (int i = 0; i < 4; ++i) {
        auto other = std::make_shared<bronx::BxFiber>([]() {});
        other->resume();
        TEST_CHECK_EQ(other->getState(), bronx::BxFiber::FINISHED);
    }

    fiber->resume();
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
    TEST_CHECK(entry_aligned);
    TEST_CHECK(resumed_aligned);
    TEST_CHECK(before_yield > 0);
    TEST_CHECK_EQ(after_yield, before_yield);
    TEST_CHECK(events == std::vector<int>({1, 2, 3}));
    fiber.reset();
    TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);
    TEST_CHECK(bronx::BxFiber::Current().get() == root.get());
}

void test_exception_lifecycle() {
    auto root = bronx::BxFiber::Current();
    const uint64_t alive = bronx::BxFiber::AliveCount();
    auto system_logger = BRONX_LOG_NAME("system");
    const auto old_level = system_logger->getLevel();
    system_logger->setLevel(bronx::BxLogLevel::NOTSET);

    int normal_runs = 0;
    for (int i = 0; i < 100; ++i) {
        auto fiber = std::make_shared<bronx::BxFiber>([]() {
            throw std::runtime_error("expected fiber exception");
        });
        fiber->resume();
        TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
        TEST_CHECK(bronx::BxFiber::Current().get() == root.get());

        fiber->reset([&normal_runs]() { ++normal_runs; });
        fiber->resume();
        TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
    }

    auto non_std = std::make_shared<bronx::BxFiber>([]() { throw 7; });
    non_std->resume();
    TEST_CHECK_EQ(non_std->getState(), bronx::BxFiber::FINISHED);
    non_std.reset();

    system_logger->setLevel(old_level);
    TEST_CHECK_EQ(normal_runs, 100);
    TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);
    TEST_CHECK(bronx::BxFiber::Current().get() == root.get());
}

void test_deep_stack_and_reset() {
    auto root = bronx::BxFiber::Current();
    TEST_CHECK(root->getStackBase() == nullptr);
    TEST_CHECK_EQ(root->getStackSize(), size_t(0));
    stack_test::Probe first;
    stack_test::Probe second;
    uintptr_t before_yield = 0;
    uintptr_t after_yield = 0;
    auto fiber = std::make_shared<bronx::BxFiber>([&] {
        stack_test::deepStack(96, first, [&] {
            volatile int marker = 0x1234;
            before_yield = reinterpret_cast<uintptr_t>(&marker);
            bronx::BxFiber::Current()->yield();
            after_yield = reinterpret_cast<uintptr_t>(&marker);
            TEST_CHECK_EQ(marker, 0x1234);
        });
    });
    const void* base = fiber->getStackBase();
    const size_t size = fiber->getStackSize();
    const uintptr_t top = reinterpret_cast<uintptr_t>(base) + size;
    TEST_CHECK_EQ(size, size_t(1024 * 1024));
    fiber->resume();
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::SUSPENDED);
    TEST_CHECK(first.touched >= 384 * 1024);
    TEST_CHECK(first.high - first.low > 128 * 1024);
    TEST_CHECK(first.low >= reinterpret_cast<uintptr_t>(base));
    TEST_CHECK(first.high + 4096 <= top);
    TEST_CHECK(before_yield >= reinterpret_cast<uintptr_t>(base) && before_yield < top);
    TEST_CHECK(first.descending);
    fiber->resume();
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
    TEST_CHECK(first.intact);
    TEST_CHECK_EQ(before_yield, after_yield);

    const auto before_reset = bronx::BxStackAllocator::Stats();
    fiber->reset([&] { stack_test::deepStack(112, second, [] {}); });
    TEST_CHECK(fiber->getStackBase() == base);
    TEST_CHECK_EQ(fiber->getStackSize(), size);
    fiber->resume();
    TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
    TEST_CHECK(second.touched >= 448 * 1024);
    TEST_CHECK(second.intact && second.descending);
    TEST_CHECK(second.low >= reinterpret_cast<uintptr_t>(base));
    TEST_CHECK(second.high + 4096 <= top);
    const auto after_reset = bronx::BxStackAllocator::Stats();
    TEST_CHECK_EQ(after_reset.mmaps, before_reset.mmaps);
    TEST_CHECK_EQ(after_reset.munmaps, before_reset.munmaps);
    TEST_CHECK_EQ(after_reset.reuses, before_reset.reuses);
    TEST_CHECK_EQ(after_reset.pooled, before_reset.pooled);
    BRONX_LOG_INFO(bronx_test::logger()) << "deep stack touched=" << first.touched
        << ", reset touched=" << second.touched << ", maximum=" << size;
}

void test_custom_stack_sizes() {
    const size_t sizes[] = {bronx::BxStackAllocator::MinStackSize, 128 * 1024,
                           512 * 1024 + 1, 2 * 1024 * 1024 + 17};
    for(size_t requested : sizes) {
        bool ran = false;
        auto fiber = std::make_shared<bronx::BxFiber>([&] {
            volatile char byte = 1;
            const auto self = bronx::BxFiber::Current();
            const auto base = reinterpret_cast<uintptr_t>(self->getStackBase());
            const auto address = reinterpret_cast<uintptr_t>(&byte);
            ran = address >= base && address < base + self->getStackSize();
        }, requested);
        TEST_CHECK_EQ(fiber->getStackSize(), bronx::BxStackAllocator::NormalizeSize(requested));
        fiber->resume();
        TEST_CHECK(ran);
        TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
    }
}

void test_isolated_stack_failures() {
    const size_t invalid[] = {1, bronx::BxStackAllocator::MinStackSize - 1,
                              std::numeric_limits<size_t>::max()};
    for(size_t size : invalid) {
        TEST_CHECK(stack_test::signaled(stack_test::runChild([=] {
            bronx::BxFiber fiber([] {}, size);
            return 42;
        }), SIGABRT));
    }
    TEST_CHECK(stack_test::signaled(stack_test::runChild([] {
        bronx::BxConfig::Lookup<uint32_t>("fiber.stack_size")->setValue(0);
        bronx::BxFiber fiber([] {});
        return 42;
    }), SIGABRT));
    // Sanitizer shadow/fake-stack mappings cannot run under this address cap.
#if !BRONX_ASAN && !BRONX_TSAN
    // These children start without a stack pool; mmap must fail under RLIMIT_AS.
    for(size_t size : {size_t(1024 * 1024), (size_t(1) << 32) + 64 * 1024}) {
        TEST_CHECK(stack_test::signaled(stack_test::runChild([=] {
            const rlimit limit{size > (size_t(1) << 32) ? rlim_t(256 * 1024 * 1024) : 0,
                               RLIM_INFINITY};
            if(::setrlimit(RLIMIT_AS, &limit) != 0) return 41;
            bronx::BxFiber fiber([] {}, size);
            return 42;
        }), SIGABRT));
    }
#endif
    TEST_CHECK(stack_test::signaled(stack_test::runChild([] {
        auto fiber = std::make_shared<bronx::BxFiber>([] {
            bronx::BxFiber::Current()->reset([] {});
        });
        fiber->resume();
        return 42;
    }), SIGABRT));
    TEST_CHECK(stack_test::signaled(stack_test::runChild([] {
        auto fiber = std::make_shared<bronx::BxFiber>([] {
            bronx::BxFiber::Current()->~BxFiber();
        });
        fiber->resume();
        return 42;
    }), SIGABRT));
    TEST_CHECK(stack_test::signaled(stack_test::runChild([] {
        auto fiber = std::make_shared<bronx::BxFiber>([] {
            auto self = bronx::BxFiber::Current();
            const auto base = reinterpret_cast<uintptr_t>(self->getStackBase());
            *reinterpret_cast<volatile char*>(base - 1) = 1;
        });
        fiber->resume();
        return 42;
    }), SIGSEGV));
    TEST_CHECK(stack_test::signaled(stack_test::runChild([] {
        stack_test::Probe probe;
        auto fiber = std::make_shared<bronx::BxFiber>([&] {
            stack_test::deepStack(512, probe, [] {});
        }, 1024 * 1024);
        fiber->resume();
        return 42;
    }), SIGSEGV));
}

void test_isolated_stack_config() {
    TEST_CHECK(stack_test::exited(stack_test::runChild([] {
        auto config = bronx::BxConfig::Lookup<uint32_t>("fiber.stack_size");
        config->setValue(512 * 1024 + 1);
        stack_test::Probe probe;
        auto fiber = std::make_shared<bronx::BxFiber>([&] {
            stack_test::deepStack(80, probe, [] {});
        });
        const void* base = fiber->getStackBase();
        const size_t size = fiber->getStackSize();
        fiber->resume();
        if(!probe.intact || probe.touched < 320 * 1024 ||
           size != bronx::BxStackAllocator::NormalizeSize(512 * 1024 + 1)) return 1;
        config->setValue(128 * 1024);
        int runs = 0;
        fiber->reset([&] { ++runs; });
        fiber->resume();
        auto later = std::make_shared<bronx::BxFiber>([&] { ++runs; });
        later->resume();
        return fiber->getStackBase() == base && fiber->getStackSize() == size
            && later->getStackSize() == 128 * 1024 && runs == 2 ? 0 : 2;
    })));
}

} // namespace

int main() {
    const int status = stack_test::runChild([] {
        test_isolated_stack_failures();
        test_isolated_stack_config();
        test_fiber_lifecycle();
        test_nested_fibers();
        test_stack_alignment_and_hold();
        test_exception_lifecycle();
        test_deep_stack_and_reset();
        test_custom_stack_sizes();
        return TEST_SUMMARY();
    });
    return stack_test::exited(status) ? 0 : 1;
}
