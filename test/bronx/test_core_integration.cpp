#include "lifecycle_test_util.h"
#include "async_logger.h"
#include "config.h"
#include "offload.h"
#include "sock_stream.h"
#include "task_queue.h"
#include "tcp_listener.h"
#include "test_paths.h"
#include "stack_pool.h"
#include <filesystem>
#include <fstream>
#include <netinet/tcp.h>
#include <numeric>

using namespace bronx;
using lifecycle_test::require;
using Clock = std::chrono::steady_clock;

namespace {
size_t entries(const char* path) {
    return std::distance(std::filesystem::directory_iterator(path),
                         std::filesystem::directory_iterator());
}
std::pair<size_t, size_t> memoryUsage() {
    std::ifstream input("/proc/self/smaps_rollup");
    std::string line;
    size_t rss = 0, pss = 0;
    while (std::getline(input, line)) {
        if (line.starts_with("Rss:")) rss = std::stoull(line.substr(4));
        if (line.starts_with("Pss:")) pss = std::stoull(line.substr(4));
    }
    return {rss, pss};
}
struct Reply {
    FiberMutex mutex;
    FiberCondition condition;
    bool done = false;
    uint64_t value = 0;
};
constexpr uint64_t salt = 0x5eeda19f;
uint64_t answer(uint64_t id) { return (id * 0x9e3779b97f4a7c15ULL) ^ salt; }

class Server : public BxTcpServer {
public:
    Server(BxIoManager* iom, TaskQueue::ptr queue, BxCpuPool::ptr cpu)
        : BxTcpServer(iom, iom), queue_(std::move(queue)), cpu_(std::move(cpu)) {}
    std::atomic<uint64_t> accepted{0}, rejected{0}, exceptions{0};
    std::atomic<bool> shuttingDown{false};
    std::array<uint64_t, 128> sequence{};
    FiberMutex sequenceMutex;
protected:
    void onConnection(BxSocket::ptr socket) override {
        socket->setRecvTimeout(5000);
        socket->setSendTimeout(5000);
        socket->setOption(IPPROTO_TCP, TCP_NODELAY, 1);
        BxSocketStream stream(socket);
        for (;;) {
            auto bytes = std::make_shared<BxByteArray>(3);
            int n = stream.readExact(bytes, 16);
            if (n == 0) return;
            if (n < 0 && shuttingDown && GetFiberErrno() == ECANCELED) return;
            require(n == 16, "integration server read");
            bytes->setPosition(0);
            auto id = bytes->readFuint64();
            require(bytes->readFuint64() == answer(id), "request checksum");
            size_t client = id >> 32;
            auto seq = id & 0xffffffff;
            require(client < sequence.size(), "request client id");
            {
                FiberMutex::Lock lock(sequenceMutex);
                require(seq == ++sequence[client], "request duplicated or lost");
            }
            auto reply = std::make_shared<Reply>();
            bool ok = queue_->trySubmit([this, reply, id] {
                uint64_t value = 0;
                try {
                    value = offload([id] {
                        if (id % 97 == 0) throw std::runtime_error("planned CPU failure");
                        return answer(id);
                    }, cpu_);
                } catch (const std::runtime_error& e) {
                    require(id % 97 == 0 && std::string_view(e.what()) == "planned CPU failure",
                            "unexpected offload failure");
                    ++exceptions;
                    value = ~answer(id);
                }
                FiberMutex::Lock lock(reply->mutex);
                reply->value = value;
                reply->done = true;
                reply->condition.notify_one();
            });
            uint64_t value = 0;
            if (ok) {
                ++accepted;
                FiberMutex::Lock lock(reply->mutex);
                reply->condition.wait(lock, [&] { return reply->done; });
                value = reply->value;
            } else ++rejected;
            bytes->clear();
            bytes->writeFuint64(id);
            bytes->writeFuint64(value);
            bytes->setPosition(0);
            require(stream.writeExact(bytes, 16) == 16, "integration server write");
        }
    }
private:
    TaskQueue::ptr queue_;
    BxCpuPool::ptr cpu_;
};
}

int main(int argc, char** argv) {
    const int seconds = argc > 1 ? std::stoi(argv[1]) : 3;
    require(seconds >= 1 && seconds <= 300, "duration range");
    const bool stress = seconds == 300;
    BRONX_LOG_ROOT()->setLevel(BxLogLevel::ERROR);
    auto logger = LoggerMgr::GetInstance()->getLogger("kernel.integration");
    logger->setLevel(BxLogLevel::INFO);
    const auto logPath = bronx_test::tempPath("integration.log");
    auto appender = std::make_shared<BxFileLogAppender>(logPath);
    appender->setAsync(true);
    appender->setFormatter(std::make_shared<BxLogFormatter>("%m%n"));
    logger->addAppender(appender);
    BRONX_LOG_INFO(logger) << "start";
    BxAsyncLoggerMgr::GetInstance()->flushAll();
    BxFiber::Current();
    const auto baseFd = entries("/proc/self/fd");
    const auto baseThreads = entries("/proc/self/task");
    const auto baseFibers = BxFiber::AliveCount();
    const auto begin = Clock::now();
    const auto inputEnd = begin + std::chrono::seconds(stress ? 270 : seconds);
    const auto finish = begin + std::chrono::seconds(stress ? 300 : seconds + 5);
    std::atomic<uint64_t> responses{0}, clientRejected{0}, ticks{0};
    std::atomic<int> done{0}, limit{stress ? 32 : 16};
    std::mutex samplesMutex;
    std::vector<uint64_t> samples;
    const int clients = stress ? 128 : 16;
    uint64_t logCount = 1;
    {
        auto cpu = std::make_shared<BxCpuPool>(BxCpuPool::BxConfig{2, 64, "integration-cpu"});
        BxIoManager iom(4, "integration", false, bronx_test::schedulerMode());
        require(iom.getMode() == bronx_test::schedulerMode(), "actual scheduler mode");
        auto scope = iom.createTaskScope();
        auto queue = scope->createQueue(64, 8);
        auto server = std::make_shared<Server>(&iom, queue, cpu);
        require(server->bind(BxAddress::LookupAny("127.0.0.1:0")), "integration bind");
        auto address = server->getSocks().front()->getLocalAddress();
        require(server->start(), "integration start");
        auto heartbeat = iom.addTimer(20, [&] { ++ticks; }, true);
        for (int c = 0; c < clients; ++c) require(iom.post([&, c] {
            uint64_t seq = 0;
            BxSocket::ptr socket;
            while (Clock::now() < inputEnd) {
                if (c >= limit.load()) {
                    if (socket) { socket->close(); socket.reset(); }
                    ::usleep(10000);
                    continue;
                }
                if (!socket) {
                    socket = BxSocket::MakeTcp(address);
                    require(socket->connect(address, 3000), "integration connect");
                    socket->setRecvTimeout(5000);
                    socket->setSendTimeout(5000);
                    socket->setOption(IPPROTO_TCP, TCP_NODELAY, 1);
                }
                BxSocketStream stream(socket, false);
                const uint64_t id = (uint64_t(c) << 32) | ++seq;
                auto bytes = std::make_shared<BxByteArray>(3);
                bytes->writeFuint64(id);
                bytes->writeFuint64(answer(id));
                bytes->setPosition(0);
                const auto start = Clock::now();
                require(stream.writeExact(bytes, 7) == 7, "fragment one");
                require(stream.writeExact(bytes, 9) == 9, "fragment two");
                bytes->clear();
                require(stream.readExact(bytes, 16) == 16, "integration client read");
                bytes->setPosition(0);
                require(bytes->readFuint64() == id, "response id");
                auto value = bytes->readFuint64();
                if (value == 0) ++clientRejected;
                else require(value == (id % 97 == 0 ? ~answer(id) : answer(id)), "response checksum");
                ++responses;
                {
                    std::lock_guard lock(samplesMutex);
                    samples.push_back(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
                }
                if (seq % 32 == 0) { socket->close(); socket.reset(); }
                ::usleep(stress && limit == 128 ? 1000 : 4000);
            }
            if (socket) socket->close();
            ++done;
        }), "integration post");
        auto config = BxConfig::Lookup<int>("kernel.test.phase", 0);
        uint64_t previous = 0, previousTicks = 0;
        while (Clock::now() < inputEnd) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - begin).count();
            if (stress) limit = elapsed >= 120 && elapsed < 210 ? 128 : 32;
            config->setValue(int(elapsed));
            require(config->getValue() == elapsed, "config readback");
            require(responses > previous && ticks > previousTicks, "integration progress stalled");
            std::vector<uint64_t> latency;
            { std::lock_guard lock(samplesMutex); latency.swap(samples); }
            std::sort(latency.begin(), latency.end());
            auto percentile = [&](size_t p) { return latency.empty() ? 0 : latency[(latency.size() - 1) * p / 100]; };
            auto [rss, pss] = memoryUsage();
            auto stackStats = BxStackAllocator::Stats();
            std::cout << "sample seconds=" << elapsed << " responses=" << responses
                      << " rps=" << responses - previous << " p50_us=" << percentile(50)
                      << " p95_us=" << percentile(95) << " p99_us=" << percentile(99)
                      << " fd=" << entries("/proc/self/fd") << " threads=" << entries("/proc/self/task")
                      << " fibers=" << BxFiber::AliveCount() << " pending_events=" << iom.getPendingEventCount()
                      << " queue_active=" << queue->accepted() - queue->completed() << std::endl;
            std::cout << "resources rss_kb=" << rss << " pss_kb=" << pss
                      << " stack_mmaps=" << stackStats.mmaps << " stack_munmaps=" << stackStats.munmaps
                      << " stack_reuses=" << stackStats.reuses << std::endl;
            BRONX_LOG_INFO(logger) << "tick " << elapsed;
            ++logCount;
            BxAsyncLoggerMgr::GetInstance()->flushAll();
            previous = responses;
            previousTicks = ticks;
        }
        while (done != clients) {
            require(Clock::now() < finish, "client drain deadline");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        server->shuttingDown = true;
        server->stop();
        require(server->waitDrain(3000), "server drain deadline");
        scope->requestClose();
        require(scope->join(), "scope join");
        cpu->drain();
        heartbeat->cancel();
        iom.stop();
        require(queue->accepted() == queue->completed(), "queue terminal balance");
        require(server->accepted == queue->completed(), "server task balance");
        require(responses == server->accepted + server->rejected, "request terminal balance");
        require(clientRejected == server->rejected, "rejection balance");
        auto stats = cpu->getStats();
        require(stats.pending == 0 && stats.active == 0 && stats.submitted == stats.completed, "CPU drain");
        require(iom.getPendingEventCount() == 0, "event drain");
        std::cout << "drained accepted=" << server->accepted << " rejected=" << server->rejected
                  << " expected_exceptions=" << server->exceptions << " ticks=" << ticks << std::endl;
    }
    BxAsyncLoggerMgr::GetInstance()->flushAll();
    std::ifstream logs(logPath);
    std::string line;
    uint64_t lines = 0;
    while (std::getline(logs, line)) ++lines;
    require(lines == logCount, "log flush line balance");
    logs.close();
    require(entries("/proc/self/fd") == baseFd, "fd baseline");
    const auto observedThreads = entries("/proc/self/task");
    if (observedThreads != baseThreads) {
        std::cout << "thread_retirement observed=" << observedThreads << " expected=" << baseThreads << std::endl;
        const auto retired = Clock::now() + std::chrono::milliseconds(100);
        // pthread_join's clear_child_tid wake can precede removal from /proc/task.
        while (entries("/proc/self/task") != baseThreads && Clock::now() < retired)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(entries("/proc/self/task") == baseThreads, "thread baseline after retirement deadline");
    require(BxFiber::AliveCount() == baseFibers, "fiber baseline");
    require(Clock::now() < finish, "drain exceeded window");
    if (stress) std::this_thread::sleep_until(finish);
    logger->clearAppenders();
    appender.reset();
    std::cout << "ALL PASS: integration mode=" << (bronx_test::schedulerMode() == BxScheduler::Mode::WorkStealing ? "steal" : "shared")
              << " duration_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count()
              << " responses=" << responses << std::endl;
    return 0;
}
