#include "reactor.h"
#include "../scheduler_test_mode.h"
#include "util.h"
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <set>

int main() {
    using Clock = std::chrono::steady_clock;
    double maximum = 0;
    for (size_t workers : {2, 4}) {
        for (size_t round = 0; round < 20; ++round) {
            std::mutex mutex;
            std::condition_variable cv;
            std::set<int> arrived;
            bool release = false;
            bronx::BxIoManager iom(workers, "", false, bronx_test::schedulerMode());
            const auto begin = Clock::now();
            for (size_t i = 0; i < workers; ++i) iom.post([&] {
                std::unique_lock lock(mutex);
                arrived.insert(bronx::GetThreadId());
                cv.notify_all();
                // Deliberately occupy each OS worker, matching the original
                // cancellation test's rendezvous before it registers any I/O.
                cv.wait(lock, [&] { return release; });
            });
            bool timely;
            {
                std::unique_lock lock(mutex);
                timely = cv.wait_until(lock, begin + std::chrono::seconds(1),
                    [&] { return arrived.size() == workers; });
                release = true;
            }
            cv.notify_all();
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
            maximum = std::max(maximum, ms);
            iom.stop();
            if (!timely) {
                std::fprintf(stderr, "WAKEUP timeout workers=%zu round=%zu elapsed_ms=%.3f\n", workers, round, ms);
                return 1;
            }
        }
    }
    std::printf("WAKEUP PASS rounds=40 max_ready_ms=%.3f\n", maximum);
}
