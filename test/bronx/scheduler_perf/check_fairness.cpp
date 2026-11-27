#include "reactor.h"
#include "../scheduler_test_mode.h"
#include "util.h"
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>

int main() {
    using Clock = std::chrono::steady_clock;
    struct State {
        size_t step = 0;
        size_t lastStartStep = 0;
        size_t completed = 0;
        double lastStartUs = 0;
        Clock::time_point queued;
    };
    std::array<State, 4> state;
    std::barrier ready(4);
    bronx::BxIoManager iom(4, "", false, bronx_test::schedulerMode());
    for (size_t i = 0; i < state.size(); ++i) iom.post([&, i] {
        const int target = bronx::GetThreadId();
        ready.arrive_and_wait();
        auto& s = state[i];
        s.queued = Clock::now();
        for (size_t n = 0; n < 32; ++n) iom.post([&, i] {
            auto& value = state[i];
            value.lastStartStep = value.step;
            value.lastStartUs = std::chrono::duration<double, std::micro>(Clock::now() - value.queued).count();
            ++value.completed;
        }, target);
        auto self = bronx::BxFiber::Current();
        for (size_t n = 0; n < 8192; ++n) {
            iom.post(self, target);
            self->yield();
            ++s.step;
        }
    });
    iom.stop();
    size_t maxStep = 0;
    double maxUs = 0;
    for (const auto& s : state) {
        if (s.completed != 32 || s.step != 8192) return 1;
        maxStep = std::max(maxStep, s.lastStartStep);
        maxUs = std::max(maxUs, s.lastStartUs);
    }
    std::printf("FAIRNESS observers=128 hot_rounds=8192 max_start_step=%zu max_start_us=%.3f\n", maxStep, maxUs);
    // Queued observers must get a turn before a later self-repost repeats.
    return maxStep == 0 ? 0 : 1;
}
