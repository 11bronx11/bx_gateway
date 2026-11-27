#include "reactor.h"
#include "fd_context.h"
#include "log.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

using Clock = std::chrono::steady_clock;
using bronx::BxFiber;
using bronx::BxIoManager;
constexpr size_t sampleStride = 31;

static void require(bool ok, const char* what) {
    if (!ok) { std::cerr << what << '\n'; std::abort(); }
}
static void requireIo(ssize_t result, const char* what) {
    if (result == 1) return;
    const int error = bronx::GetFiberErrno();
    std::cerr << what << ": result=" << result << " fiber_errno=" << error
              << " (" << std::strerror(error) << ")\n";
    std::abort();
}
static double micros(Clock::duration elapsed) {
    return std::chrono::duration<double, std::micro>(elapsed).count();
}
[[gnu::noinline]] static void burn(size_t iterations) {
    uint64_t value = 1234567;
    for (size_t i = 0; i < iterations; ++i) {
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
    }
    asm volatile("" : : "r"(value) : "memory");
}
struct Latch {
    std::atomic<size_t> count{0};
    std::mutex mutex;
    std::condition_variable cv;
    const size_t total;
    explicit Latch(size_t n) : total(n) {}
    void done() {
        if (count.fetch_add(1) + 1 == total) {
            std::lock_guard<std::mutex> lock(mutex);
            cv.notify_one();
        }
    }
    void wait() {
        std::unique_lock<std::mutex> lock(mutex);
        require(cv.wait_for(lock, std::chrono::seconds(30), [&] { return count == total; }), "completion timeout");
    }
};
struct alignas(64) Count { std::atomic<uint64_t> value{0}; };
struct Observation {
    std::vector<std::atomic<unsigned char>> seen;
    std::vector<double> latency;
    std::array<Count, 4> cpu;
    explicit Observation(size_t n) : seen(n), latency((n + sampleStride - 1) / sampleStride, -1) {}
    void mark(size_t id) {
        require(seen[id].fetch_add(1, std::memory_order_relaxed) == 0, "duplicate task/step");
        int current = sched_getcpu();
        require(current >= 0 && current < 4, "benchmark requires CPUs 0..3");
        cpu[current].value.fetch_add(1, std::memory_order_relaxed);
    }
    void verify() const {
        for (const auto& value : seen) require(value == 1, "missing task/step");
    }
};
static double cpuMicros(const rusage& usage) {
    return 1e6 * (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec)
        + usage.ru_utime.tv_usec + usage.ru_stime.tv_usec;
}
struct Pair {
    int fd[2];
    Pair() {
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0, "socketpair");
        for (int value : fd) bronx::FdMgr::GetInstance()->get(value, true);
    }
    ~Pair() {
        for (int value : fd) { close(value); bronx::FdMgr::GetInstance()->del(value); }
    }
};

int main(int argc, char** argv) {
    require(argc == 3 || argc == 4, "usage: bench_MODE workload workers [scale]");
    const std::string workload = argv[1];
    const size_t workers = std::stoul(argv[2]);
    const size_t scale = argc == 4 ? std::stoul(argv[3]) : 1;
    require(scale > 0 && scale <= 16, "scale must be 1..16");
    require(workers == 1 || workers == 2 || workers == 4, "workers must be 1, 2 or 4");
    BRONX_LOG_ROOT()->setLevel(bronx::BxLogLevel::ERROR);
    BRONX_LOG_NAME("system")->setLevel(bronx::BxLogLevel::ERROR);
    const bool yields = workload == "yield";
    const bool timers = workload == "timer";
    const bool sockets = workload == "socket";
    const bool cpu = workload == "cpu";
    const bool mixed = workload == "mixed";
    const bool fanout = workload == "fanout" || workload == "skew";
    const bool batch = workload == "batch";
    require(yields || timers || sockets || cpu || mixed || fanout || batch || workload == "external", "unknown workload");
    const size_t chains = 128;
    const size_t rounds = (yields ? 1024 : timers ? 64 : 256) * scale;
    const size_t tasks = (yields || timers || sockets) ? chains * rounds : ((cpu || mixed) ? 16384 : 131072) * scale;
    Observation observed(tasks);
    std::vector<double> startLatency((yields || timers || sockets) ? chains : 0);
    Latch completed((yields || timers) ? chains : sockets ? chains * 2 : tasks);
    BxIoManager iom(workers, "bench", true, std::string(BENCH_MODE) == "steal"
        ? BxIoManager::Mode::WorkStealing : BxIoManager::Mode::SharedFifo);

    // Warm the allocator, Fiber stacks and workers before the timed workload.
    Latch warm(4096);
    for (size_t i = 0; i < warm.total; ++i) iom.post([&] { warm.done(); });
    warm.wait();
    std::vector<std::unique_ptr<Pair>> pairs;
    if (sockets) for (size_t i = 0; i < chains; ++i) pairs.push_back(std::make_unique<Pair>());
    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);
    const auto begin = Clock::now();
    auto postTask = [&](size_t id) {
        const auto queued = id % sampleStride == 0 ? Clock::now() : Clock::time_point{};
        iom.post([&, id, queued] {
            if (id % sampleStride == 0) observed.latency[id / sampleStride] = micros(Clock::now() - queued);
            if (cpu) burn(12000);
            if (mixed) burn(id % 100 == 0 ? 1000000 : 2000);
            observed.mark(id);
            completed.done();
        });
    };
    if (yields || timers) {
        for (size_t i = 0; i < chains; ++i) iom.post([&, i] {
            startLatency[i] = micros(Clock::now() - begin);
            auto self = BxFiber::Current();
            for (size_t j = 0; j < rounds; ++j) {
                const size_t id = i * rounds + j;
                const auto queued = id % sampleStride == 0 ? Clock::now() : Clock::time_point{};
                if (yields) { iom.post(self); self->yield(); }
                else usleep(1000);
                if (id % sampleStride == 0) observed.latency[id / sampleStride] = micros(Clock::now() - queued);
                observed.mark(id);
            }
            completed.done();
        });
    } else if (sockets) {
        for (size_t i = 0; i < chains; ++i) {
            iom.post([&, i] {
                char byte;
                for (size_t j = 0; j < rounds; ++j) {
                    requireIo(read(pairs[i]->fd[1], &byte, 1), "server read");
                    requireIo(write(pairs[i]->fd[1], &byte, 1), "server write");
                }
                completed.done();
            });
            iom.post([&, i] {
                char byte = 'x';
                startLatency[i] = micros(Clock::now() - begin);
                for (size_t j = 0; j < rounds; ++j) {
                    const size_t id = i * rounds + j;
                    const auto queued = id % sampleStride == 0 ? Clock::now() : Clock::time_point{};
                    requireIo(write(pairs[i]->fd[0], &byte, 1), "client write");
                    requireIo(read(pairs[i]->fd[0], &byte, 1), "client read");
                    require(byte == 'x', "client byte");
                    if (id % sampleStride == 0) observed.latency[id / sampleStride] = micros(Clock::now() - queued);
                    observed.mark(id);
                }
                completed.done();
            });
        }
    } else if (fanout) {
        const size_t roots = workload == "skew" ? 1 : 32;
        for (size_t root = 0; root < roots; ++root) iom.post([&, root, roots] {
            for (size_t id = root * (tasks / roots); id < (root + 1) * (tasks / roots); ++id) postTask(id);
        });
    } else if (batch) {
        for (size_t base = 0; base < tasks; base += 64) {
            std::vector<std::function<void()>> callbacks;
            for (size_t id = base; id < base + 64; ++id) {
                const auto queued = id % sampleStride == 0 ? Clock::now() : Clock::time_point{};
                callbacks.emplace_back([&, id, queued] {
                    if (id % sampleStride == 0) observed.latency[id / sampleStride] = micros(Clock::now() - queued);
                    observed.mark(id);
                    completed.done();
                });
            }
            iom.post(callbacks.begin(), callbacks.end());
        }
    } else {
        for (size_t id = 0; id < tasks; ++id) postTask(id);
    }
    completed.wait();
    const auto end = Clock::now();
    getrusage(RUSAGE_SELF, &after);
    const auto stopBegin = Clock::now();
    iom.stop();
    const double stopMs = micros(Clock::now() - stopBegin) / 1000;
    observed.verify();
    auto latency = observed.latency;
    latency.erase(std::remove(latency.begin(), latency.end(), -1), latency.end());
    std::sort(latency.begin(), latency.end());
    std::sort(startLatency.begin(), startLatency.end());
    const double elapsed = micros(end - begin);
    std::cout << "RESULT {\"mode\":\"" << BENCH_MODE << "\",\"workload\":\"" << workload
        << "\",\"workers\":" << workers << ",\"scale\":" << scale << ",\"tasks\":" << tasks << std::fixed << std::setprecision(3)
        << ",\"wall_ms\":" << elapsed / 1000 << ",\"ops_per_sec\":" << tasks * 1e6 / elapsed
        << ",\"cpu_ms\":" << (cpuMicros(after) - cpuMicros(before)) / 1000
        << ",\"cpu_us_per_op\":" << (cpuMicros(after) - cpuMicros(before)) / tasks
        << ",\"p50_us\":" << latency[latency.size() / 2]
        << ",\"p99_us\":" << latency[latency.size() * 99 / 100]
        << ",\"start_p99_us\":" << (startLatency.empty() ? 0 : startLatency[startLatency.size() * 99 / 100])
        << ",\"nvcsw\":" << after.ru_nvcsw - before.ru_nvcsw
        << ",\"nivcsw\":" << after.ru_nivcsw - before.ru_nivcsw
        << ",\"stop_ms\":" << stopMs << ",\"cpu_counts\":[";
    for (size_t i = 0; i < 4; ++i) std::cout << (i ? "," : "") << observed.cpu[i].value.load();
    std::cout << "]}" << std::endl;
}
