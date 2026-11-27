#include "lifecycle_test_util.h"
#include "offload.h"
#include <filesystem>

using namespace bronx;
using namespace lifecycle_test;

static std::atomic<int> waitFd{-1};
static void observe(int fd) { waitFd = fd; }

struct CpuError : std::runtime_error {
    CpuError() : std::runtime_error("migrated CPU exception") {}
    int value = 73;
};

static void migration(int kind) {
    auto pool = std::make_shared<BxCpuPool>(BxCpuPool::BxConfig{1});
    BxIoManager iom(2, "offload-migration", false, bronx_test::schedulerMode());
    auto ids = workers(iom);
    std::atomic<bool> release{false}, started{false}, done{false};
    detail::SetOffloadWaitObserverForTest(observe);
    auto fiber = std::make_shared<BxFiber>([&] {
        auto cpu = [&] {
            started = true;
            release.wait(false);
            require(!BxIoManager::Current(), "CPU work ran on reactor");
        };
        if (kind == 0) {
            auto value = offload([&] { cpu(); return std::make_unique<int>(42); }, pool);
            require(value && *value == 42, "migrated offload result damaged");
        } else if (kind == 1) {
            try { offload([&]() -> int { cpu(); throw CpuError(); }, pool); TEST_FAIL("exception lost"); }
            catch (const CpuError& e) { TEST_CHECK_EQ(e.value, 73); TEST_CHECK(std::string(e.what()) == "migrated CPU exception"); }
        } else {
            offload([&] { cpu(); }, pool);
        }
        require(GetThreadId() == ids[1], "offload did not resume on another worker");
        done = true;
    });
    iom.post(fiber, ids[0]);
    await([&] { return started && waitFd >= 0 && fiber->getState() == BxFiber::SUSPENDED; }, "offload did not park");
    const int fd = waitFd;
    // Detach the actual read wait, then deliver its completion on a chosen worker.
    require(iom.dropEvent(fd, BxIoManager::EV_IN), "offload event detach failed");
    release = true;
    release.notify_all();
    pool->drain();
    require(iom.post(fiber, ids[1]), "offload continuation rejected");
    await([&] { return done.load(); }, "migrated offload did not finish");
    iom.stop();
    pool.reset();
    detail::SetOffloadWaitObserverForTest(nullptr);
    TEST_CHECK(!FdMgr::GetInstance()->get(fd));
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
}

static size_t fdCount() {
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator{});
}

struct Resource {
    explicit Resource(std::atomic<int>& count) : destroyed(count) {}
    ~Resource() { ++destroyed; }
    std::atomic<int>& destroyed;
};

static void late_completion(bool throws) {
    BxFiber::Current();
    const auto alive = BxFiber::AliveCount();
    const auto fds = fdCount();
    std::atomic<int> destroyed{0};
    auto pool = std::make_shared<BxCpuPool>(BxCpuPool::BxConfig{1});
    auto capture = std::make_shared<Resource>(destroyed);
    std::weak_ptr<Resource> weak = capture;
    std::atomic<bool> release{false}, started{false}, cancelled{false};
    int fd = -1;
    detail::SetOffloadWaitObserverForTest(observe);
    {
        BxIoManager iom(2, "offload-cancel", false, bronx_test::schedulerMode());
        const auto ids = workers(iom);
        auto fiber = std::make_shared<BxFiber>([&, capture = std::move(capture)] {
            try {
                offload([&, capture] {
                    started = true;
                    release.wait(false);
                    require(capture != nullptr, "cancel destroyed CPU captures");
                    if (throws) throw CpuError();
                    return std::make_unique<Resource>(destroyed);
                }, pool);
                TEST_FAIL("cancelled offload returned a result");
            } catch (const std::system_error& e) {
                require(e.code().value() == ECANCELED, "wrong offload cancellation error");
                require(GetThreadId() == ids[1], "cancelled offload did not migrate");
                cancelled = true;
            }
        });
        iom.post(fiber, ids[0]);
        await([&] { return started && waitFd >= 0 && fiber->getState() == BxFiber::SUSPENDED; }, "cancel wait not armed");
        fd = waitFd;
        auto ctx = FdMgr::GetInstance()->get(fd);
        require(iom.dropEvent(fd, BxIoManager::EV_IN), "cancel detach failed");
        ctx->bumpCancelGen(false);
        iom.post(fiber, ids[1]);
        await([&] { return cancelled.load(); }, "offload not cancelled");
        iom.stop();
        TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
        TEST_CHECK(ctx->getIOManager() == nullptr);
    }
    require(!weak.expired() && destroyed == 0, "CPU state released before late completion");
    require(FdMgr::GetInstance()->get(fd) != nullptr, "late writer lost its eventfd");
    const int sentinel = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    require(sentinel >= 0 && sentinel != fd, "live offload fd was reused");
    release = true;
    release.notify_all();
    pool->drain();
    pool.reset();
    detail::SetOffloadWaitObserverForTest(nullptr);
    TEST_CHECK(weak.expired());
    TEST_CHECK_EQ(destroyed.load(), throws ? 1 : 2);
    TEST_CHECK(!FdMgr::GetInstance()->get(fd));
    uint64_t value;
    TEST_CHECK_EQ(read_f(sentinel, &value, sizeof(value)), ssize_t(-1));
    TEST_CHECK_EQ(errno, EAGAIN);
    ::close(sentinel);
    TEST_CHECK_EQ(fdCount(), fds);
    TEST_CHECK_EQ(BxFiber::AliveCount(), alive);
}

int main(int argc, char** argv) {
    const Case cases[]{{"result", [] { migration(0); }}, {"exception", [] { migration(1); }},
        {"void", [] { migration(2); }}, {"late-result", [] { late_completion(false); }},
        {"late-exception", [] { late_completion(true); }}};
    return run(argc, argv, cases);
}
