#include "fiber_sync.h"
#include "log.h"
#include "reactor.h"
#include "util.h"
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
using bronx::BxFiber;
using bronx::BxIoManager;

static void require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}

static double micros(Clock::duration elapsed) {
    return std::chrono::duration<double, std::micro>(elapsed).count();
}

template<class Pred>
static void await(Pred pred, const char* message) {
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!pred()) {
        require(Clock::now() < deadline, message);
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

struct Latch {
    std::mutex mutex;
    std::condition_variable cv;
    size_t remaining;
    explicit Latch(size_t count) : remaining(count) {}
    void done() {
        std::lock_guard lock(mutex);
        if (--remaining == 0) cv.notify_one();
    }
    void wait(std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
        std::unique_lock lock(mutex);
        require(cv.wait_for(lock, timeout, [&] { return remaining == 0; }),
                "completion timeout");
    }
};

static std::vector<int> workers(BxIoManager& iom) {
    std::vector<int> ids(iom.getThreadCount());
    std::barrier gate(ids.size() + 1);
    Latch completed(ids.size());
    for (size_t i = 0; i < ids.size(); ++i) require(iom.post([&, i] {
        ids[i] = bronx::GetThreadId();
        gate.arrive_and_wait();
        completed.done();
    }), "worker rendezvous rejected");
    gate.arrive_and_wait();
    completed.wait();
    return ids;
}

struct Result {
    size_t operations = 0;
    size_t clients = 0, holdMs = 0, verified = 0, maxInside = 0;
    size_t parallelResources = 0;
    double wallUs = 0;
    double firstGroupUs = 0, secondGroupUs = 0, secondStartUs = -1;
    double probeUs = -1;
    bool probeBeforeUnlock = false;
    std::vector<double> waits;
};

template<class Mutex>
static Result shortWork(BxIoManager& iom, const std::vector<int>& ids, size_t rounds) {
    Mutex mutex;
    uint64_t counter = 0;
    std::barrier gate(ids.size() + 1);
    Latch completed(ids.size());
    std::vector<std::vector<double>> samples(ids.size());
    for (auto& values : samples) values.reserve((rounds + 63) / 64);
    for (size_t i = 0; i < ids.size(); ++i) require(iom.post([&, i] {
        gate.arrive_and_wait();
        for (size_t n = 0; n < rounds; ++n) {
            const bool sampled = n % 64 == 0;
            const auto queued = sampled ? Clock::now() : Clock::time_point{};
            {
                std::unique_lock lock(mutex);
                const auto acquired = sampled ? Clock::now() : Clock::time_point{};
                ++counter;
                if (sampled) samples[i].push_back(micros(acquired - queued));
            }
        }
        completed.done();
    }, ids[i]), "short task rejected");
    const auto begin = Clock::now();
    gate.arrive_and_wait();
    completed.wait();
    Result result;
    result.wallUs = micros(Clock::now() - begin);
    result.operations = ids.size() * rounds;
    require(counter == result.operations, "lost counter updates");
    for (auto& values : samples) result.waits.insert(result.waits.end(), values.begin(), values.end());
    return result;
}

template<class Mutex>
static Result heldWork(BxIoManager& iom, const std::vector<int>& ids, size_t holdMs) {
    Mutex mutex;
    std::unique_lock held(mutex);
    size_t counter = 0;
    std::atomic<size_t> attempted{0};
    std::atomic<bool> probeDone{false};
    Latch completed(ids.size() + 1);
    Result result;
    result.clients = ids.size();
    result.holdMs = holdMs;
    result.waits.resize(ids.size());
    const auto begin = Clock::now();
    for (size_t i = 0; i < ids.size(); ++i) require(iom.post([&, i] {
        const auto queued = Clock::now();
        ++attempted;
        {
            std::unique_lock lock(mutex);
            result.waits[i] = micros(Clock::now() - queued);
            ++counter;
        }
        completed.done();
    }, ids[i]), "contender rejected");
    await([&] { return attempted == ids.size(); }, "contenders did not start");
    const auto queued = Clock::now();
    require(iom.post([&] {
        result.probeUs = micros(Clock::now() - queued);
        probeDone = true;
        completed.done();
    }, ids[0]), "unrelated task rejected");
    // The management thread owns and releases both lock types on the same thread.
    std::this_thread::sleep_until(queued + std::chrono::milliseconds(holdMs));
    result.probeBeforeUnlock = probeDone.load();
    held.unlock();
    completed.wait();
    result.wallUs = micros(Clock::now() - begin);
    result.operations = ids.size();
    require(counter == result.operations, "held work lost updates");
    return result;
}

template<class Mutex>
static Result waitingWork(BxIoManager& iom, const std::vector<int>& ids) {
    require(ids.size() == 2, "wait workload needs exactly two workers");
    Mutex mutex;
    size_t counter = 0;
    std::atomic<bool> entered{false}, attempted{false}, released{false}, probeDone{false};
    Latch completed(3);
    Result result;
    result.waits.resize(1);
    const auto begin = Clock::now();
    auto owner = std::make_shared<BxFiber>([&] {
        {
            std::unique_lock lock(mutex);
            auto self = BxFiber::Current();
            iom.addTimer(100, [&, self] {
                require(iom.post(self, ids[0]), "owner continuation rejected");
            });
            entered = true;
            self->yield();
            // std::mutex must be unlocked on its original OS thread.
            require(bronx::GetThreadId() == ids[0], "owner migrated while holding mutex");
            ++counter;
            released = true;
        }
        completed.done();
    });
    require(iom.post(owner, ids[0]), "owner rejected");
    await([&] { return entered && owner->getState() == BxFiber::SUSPENDED; }, "owner did not suspend");
    require(iom.post([&] {
        const auto queued = Clock::now();
        attempted = true;
        {
            std::unique_lock lock(mutex);
            result.waits[0] = micros(Clock::now() - queued);
            ++counter;
        }
        completed.done();
    }, ids[1]), "waiting contender rejected");
    await([&] { return attempted.load(); }, "waiting contender did not start");
    require(!released.load(), "owner released before contention was established");
    const auto queued = Clock::now();
    require(iom.post([&] {
        result.probeUs = micros(Clock::now() - queued);
        result.probeBeforeUnlock = !released.load();
        probeDone = true;
        completed.done();
    }, ids[1]), "waiting probe rejected");
    completed.wait();
    result.wallUs = micros(Clock::now() - begin);
    result.operations = 2;
    require(counter == 2 && probeDone, "waiting work did not finish");
    return result;
}

static void holdResource(BxIoManager& iom, const std::string& workload, size_t holdMs) {
    if (workload == "long_wait") {
        const int target = bronx::GetThreadId();
        auto self = BxFiber::Current();
        iom.addTimer(holdMs, [&iom, self, target] {
            require(iom.post(self, target), "resource continuation rejected");
        });
        self->yield();
        require(bronx::GetThreadId() == target, "resource owner migrated");
    } else if (workload == "long_sleep") {
        timespec delay{static_cast<time_t>(holdMs / 1000),
                       static_cast<long>((holdMs % 1000) * 1000000)};
        while (nanosleep_f(&delay, &delay) != 0) require(errno == EINTR, "resource sleep failed");
    } else {
        const auto end = Clock::now() + std::chrono::milliseconds(holdMs);
        uint64_t value = 1234567;
        do {
            for (size_t i = 0; i < 256; ++i) {
                value ^= value << 13;
                value ^= value >> 7;
                value ^= value << 17;
            }
            asm volatile("" : : "r"(value) : "memory");
        } while (Clock::now() < end);
    }
}

template<class Mutex>
static Result longWork(BxIoManager& iom, const std::vector<int>& ids,
                       const std::string& workload, size_t clients, size_t rounds, size_t holdMs) {
    require(workload != "long_wait" || clients == ids.size(),
            "long_wait needs one client per worker to keep thread-mutex ownership valid");
    Mutex mutex;
    const size_t total = clients * rounds;
    std::vector<unsigned char> seen(total, 0);
    std::atomic<size_t> ready{0}, inside{0}, maximum{0};
    std::atomic<bool> go{false};
    uint64_t counter = 0, checksum = 0;
    Latch completed(clients);
    Result result;
    result.waits.resize(total);
    result.clients = clients;
    result.holdMs = holdMs;
    for (size_t i = 0; i < clients; ++i) require(iom.post([&, i] {
        ++ready;
        go.wait(false);
        for (size_t n = 0; n < rounds; ++n) {
            const size_t request = i * rounds + n;
            const auto queued = Clock::now();
            {
                std::unique_lock lock(mutex);
                result.waits[request] = micros(Clock::now() - queued);
                require(inside.fetch_add(1) == 0, "concurrent access to exclusive resource");
                maximum = 1;
                require(seen[request]++ == 0, "duplicate resource request");
                holdResource(iom, workload, holdMs);
                ++counter;
                checksum += request;
                require(inside.fetch_sub(1) == 1, "resource ownership lost");
            }
        }
        completed.done();
    }, workload == "long_wait" ? ids[i] : -1), "resource client rejected");
    await([&] { return ready >= std::min(clients, ids.size()); }, "resource clients did not start");
    const auto begin = Clock::now();
    go = true;
    go.notify_all();
    completed.wait(std::chrono::milliseconds(total * holdMs) + std::chrono::seconds(5));
    result.wallUs = micros(Clock::now() - begin);
    require(counter == total && checksum == total * (total - 1) / 2, "lost resource updates");
    require(inside == 0 && maximum == 1, "resource not released");
    for (auto value : seen) require(value == 1, "missing resource request");
    result.operations = total;
    result.verified = total;
    result.maxInside = maximum;
    return result;
}

template<class Mutex>
static Result mixedWork(BxIoManager& iom, const std::vector<int>& ids,
                        size_t clients, size_t rounds, size_t holdMs) {
    require(clients >= ids.size(), "mixed workload needs at least one client per worker");
    Mutex mutexes[2];
    const size_t perGroup = clients * rounds;
    std::vector<unsigned char> seen(perGroup * 2, 0);
    std::atomic<size_t> ready{0}, inside[2]{}, active{0}, maximum{0};
    std::atomic<size_t> remaining[2]{clients, clients};
    std::atomic<bool> go{false};
    std::atomic<double> secondStart{-1};
    uint64_t counters[2]{}, checksums[2]{};
    double groupUs[2]{};
    Clock::time_point begin;
    Latch completed(clients * 2);
    Result result;
    result.waits.resize(perGroup * 2);
    result.clients = clients;
    result.holdMs = holdMs;
    for (size_t group = 0; group < 2; ++group) {
        for (size_t i = 0; i < clients; ++i) require(iom.post([&, group, i] {
            if (group == 0) ++ready;
            go.wait(false);
            for (size_t n = 0; n < rounds; ++n) {
                const size_t request = group * perGroup + i * rounds + n;
                const auto queued = Clock::now();
                {
                    std::unique_lock lock(mutexes[group]);
                    result.waits[request] = micros(Clock::now() - queued);
                    require(inside[group].fetch_add(1) == 0, "concurrent access to one mixed resource");
                    const size_t current = active.fetch_add(1) + 1;
                    size_t previous = maximum.load();
                    while (previous < current && !maximum.compare_exchange_weak(previous, current)) {}
                    if (group == 1) {
                        double unset = -1;
                        secondStart.compare_exchange_strong(unset, micros(Clock::now() - begin));
                    }
                    require(seen[request]++ == 0, "duplicate mixed request");
                    holdResource(iom, "long_sleep", holdMs);
                    ++counters[group];
                    checksums[group] += request;
                    --active;
                    require(inside[group].fetch_sub(1) == 1, "mixed resource ownership lost");
                }
            }
            if (remaining[group].fetch_sub(1) == 1) groupUs[group] = micros(Clock::now() - begin);
            completed.done();
        }), "mixed client rejected");
        // Model a burst for A before B arrives, with the same order for both locks.
        if (group == 0) await([&] { return ready >= ids.size(); }, "mixed clients did not start");
    }
    begin = Clock::now();
    go = true;
    go.notify_all();
    completed.wait(std::chrono::milliseconds(perGroup * 2 * holdMs) + std::chrono::seconds(5));
    result.wallUs = micros(Clock::now() - begin);
    require(counters[0] == perGroup && counters[1] == perGroup, "missing mixed resource updates");
    require(checksums[0] == perGroup * (perGroup - 1) / 2
        && checksums[1] == perGroup * (3 * perGroup - 1) / 2, "mixed checksum mismatch");
    require(active == 0 && inside[0] == 0 && inside[1] == 0, "mixed resources not released");
    for (auto value : seen) require(value == 1, "missing mixed request");
    result.operations = result.verified = perGroup * 2;
    result.maxInside = 1;
    result.parallelResources = maximum;
    result.firstGroupUs = groupUs[0];
    result.secondGroupUs = groupUs[1];
    result.secondStartUs = secondStart;
    return result;
}

static double cpuMicros(const rusage& usage) {
    return 1e6 * (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec)
        + usage.ru_utime.tv_usec + usage.ru_stime.tv_usec;
}

template<class Mutex>
static int run(const std::string& lock, const std::string& workload,
               const std::string& mode, size_t count, size_t rounds, size_t holdMs, size_t clients) {
    BxIoManager iom(count, "lock-bench", false, mode == "steal"
        ? BxIoManager::Mode::WorkStealing : BxIoManager::Mode::SharedFifo);
    const auto ids = workers(iom);
    // Warm uncontended lock bookkeeping outside the timed workload.
    Mutex warm;
    for (size_t i = 0; i < 1000; ++i) { std::unique_lock held(warm); }
    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);
    const bool isLong = workload.starts_with("long_");
    auto result = workload == "mixed" ? mixedWork<Mutex>(iom, ids, clients, rounds, holdMs)
        : isLong ? longWork<Mutex>(iom, ids, workload, clients, rounds, holdMs)
        : workload == "short" ? shortWork<Mutex>(iom, ids, rounds)
        : workload == "held" ? heldWork<Mutex>(iom, ids, holdMs) : waitingWork<Mutex>(iom, ids);
    getrusage(RUSAGE_SELF, &after);
    iom.stop();
    std::sort(result.waits.begin(), result.waits.end());
    require(!result.waits.empty(), "no acquisition samples");
    std::printf("RESULT {\"lock\":\"%s\",\"workload\":\"%s\",\"mode\":\"%s\","
        "\"workers\":%zu,\"rounds\":%zu,\"operations\":%zu,\"clients\":%zu,"
        "\"hold_ms\":%zu,\"verified\":%zu,\"max_inside\":%zu,\"wall_ms\":%.3f,"
        "\"parallel_resources\":%zu,\"first_group_ms\":%.3f,\"second_group_ms\":%.3f,\"second_start_ms\":%.3f,"
        "\"ops_per_sec\":%.3f,\"cpu_ms\":%.3f,\"wait_p50_us\":%.3f,\"wait_p99_us\":%.3f,"
        "\"probe_us\":%.3f,\"probe_before_unlock\":%s,\"nvcsw\":%ld,\"nivcsw\":%ld}\n",
        lock.c_str(), workload.c_str(), mode.c_str(), count,
        workload == "short" || isLong || workload == "mixed" ? rounds : 0,
        result.operations, result.clients, result.holdMs, result.verified, result.maxInside,
        result.wallUs / 1000, result.parallelResources, result.firstGroupUs / 1000,
        result.secondGroupUs / 1000, result.secondStartUs / 1000,
        result.operations * 1e6 / result.wallUs,
        (cpuMicros(after) - cpuMicros(before)) / 1000,
        result.waits[result.waits.size() / 2], result.waits[result.waits.size() * 99 / 100],
        result.probeUs, result.probeBeforeUnlock ? "true" : "false",
        after.ru_nvcsw - before.ru_nvcsw, after.ru_nivcsw - before.ru_nivcsw);
    return 0;
}

int main(int argc, char** argv) {
    require(argc >= 5 && argc <= 8,
            "usage: bench_lock fiber|thread workload shared|steal workers [rounds [hold_ms [clients]]]");
    const std::string lock = argv[1], workload = argv[2], mode = argv[3];
    require(lock == "fiber" || lock == "thread", "unknown lock");
    require(workload == "short" || workload == "held" || workload == "wait"
        || workload == "long_busy" || workload == "long_sleep" || workload == "long_wait"
        || workload == "mixed", "unknown workload");
    require(mode == "shared" || mode == "steal", "unknown scheduler mode");
    const size_t count = std::stoul(argv[4]);
    const size_t rounds = argc >= 6 ? std::stoul(argv[5]) : 10000;
    const size_t holdMs = argc >= 7 ? std::stoul(argv[6]) : workload == "held" ? 100 : 10;
    const size_t clients = argc >= 8 ? std::stoul(argv[7]) : count;
    require(count > 0 && count <= 64 && rounds > 0 && rounds <= 10000000, "invalid workload size");
    require(clients > 0 && clients <= 1024 && holdMs > 0 && holdMs <= 1000, "invalid resource workload");
    require(!(workload.starts_with("long_") || workload == "mixed")
        || rounds <= 1000000 / clients, "too many resource requests");
    BRONX_LOG_ROOT()->setLevel(bronx::BxLogLevel::ERROR);
    BRONX_LOG_NAME("system")->setLevel(bronx::BxLogLevel::ERROR);
    return lock == "fiber" ? run<bronx::FiberMutex>(lock, workload, mode, count, rounds, holdMs, clients)
                           : run<std::mutex>(lock, workload, mode, count, rounds, holdMs, clients);
}
