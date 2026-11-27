#pragma once

#include "scheduler_test_mode.h"
#include "stack_test_util.h"
#include "test_util.h"
#include "reactor.h"
#include "util.h"
#include <array>
#include <barrier>
#include <cstdio>
#include <string_view>

namespace lifecycle_test {
inline void require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::fflush(nullptr);
        ::_exit(1);
    }
}

template<class Pred>
void await(Pred pred, const char* message) {
    const auto deadline = bronx_test::now_ms() + 3000;
    while (!pred()) {
        require(bronx_test::now_ms() < deadline, message);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

inline std::array<int, 2> workers(bronx::BxIoManager& iom) {
    std::array<int, 2> ids{};
    std::barrier gate(3);
    std::atomic<int> departed{0};
    for (int i = 0; i < 2; ++i) iom.post([&, i] {
        ids[i] = bronx::GetThreadId();
        gate.arrive_and_wait();
        ++departed;
    });
    gate.arrive_and_wait();
    await([&] { return departed == 2; }, "workers did not leave rendezvous");
    return ids;
}

inline void migrate(bronx::BxIoManager& iom, int target) {
    require(iom.post(bronx::BxFiber::Current(), target), "migration post rejected");
    bronx::BxFiber::yieldToSched();
    require(bronx::GetThreadId() == target, "fiber did not migrate");
}

struct Case { const char* name; void (*run)(); };
template<size_t N>
int run(int argc, char** argv, const Case (&cases)[N]) {
    bool selected = false;
    for (auto& test : cases) {
        if (argc > 1 && std::string_view(argv[1]) != test.name) continue;
        selected = true;
        const int status = stack_test::runChild([&] {
            bronx_test::checks() = 0;
            bronx_test::failed() = 0;
            test.run();
            return TEST_SUMMARY();
        }, std::chrono::seconds(10));
        std::fprintf(stderr, "%s: %s\n", test.name,
                     stack_test::exited(status) ? "PASS" : "FAIL");
        TEST_CHECK(stack_test::exited(status));
    }
    TEST_CHECK(selected);
    return TEST_SUMMARY();
}
}
