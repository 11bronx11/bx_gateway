#include "lifecycle_test_util.h"
#include "config.h"
#include "fiber_sync.h"
#include "stack_pool.h"
#include <fcntl.h>
#include <sys/socket.h>

using namespace bronx;
using namespace lifecycle_test;

static void fd_contracts() {
    BxFdManager manager;
    TEST_CHECK(!manager.get(-1, true));
    TEST_CHECK(!manager.get(9999));
    int pair[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair");
    int high = ::fcntl(pair[0], F_DUPFD_CLOEXEC, 256);
    require(high >= 256, "high fd duplicate");
    std::array<BxFdCtx::ptr, 8> contexts;
    std::array<std::thread, 8> threads;
    std::barrier gate(8);
    for (size_t i = 0; i < threads.size(); ++i) threads[i] = std::thread([&, i] {
        gate.arrive_and_wait();
        contexts[i] = manager.get(high, true);
    });
    for (auto& thread : threads) thread.join();
    for (auto& ctx : contexts) {
        TEST_CHECK(ctx == contexts.front());
        TEST_CHECK(ctx->isInit() && ctx->isSocket() && ctx->getSysNonblock());
    }
    auto ctx = contexts.front();
    ctx->setTimeout(SO_RCVTIMEO, 31);
    ctx->setTimeout(SO_SNDTIMEO, 47);
    ctx->bumpCancelGen(false);
    TEST_CHECK_EQ(ctx->getCancelGen(false), uint64_t(1));
    TEST_CHECK_EQ(ctx->getCancelGen(true), uint64_t(0));
    TEST_CHECK_EQ(ctx->getTimeout(SO_RCVTIMEO), uint64_t(31));
    TEST_CHECK_EQ(ctx->getTimeout(SO_SNDTIMEO), uint64_t(47));
    manager.del(high);
    TEST_CHECK(!manager.get(high));
    ::close(high);
    ::close(pair[0]);
    ::close(pair[1]);
}

static void timer_contracts() {
    struct Timers : BxTimerManager { void onEarliestChanged() override {} } timers;
    TEST_CHECK(!timers.hasTimer());
    TEST_CHECK_EQ(timers.nextTimeout(), ~uint64_t(0));
    int called = 0;
    auto active = timers.addTimer(10000, [&] { ++called; });
    TEST_CHECK(active->refresh());
    TEST_CHECK(active->reset(0, true));
    std::vector<std::function<void()>> callbacks;
    timers.collectExpired(callbacks);
    TEST_CHECK_EQ(callbacks.size(), size_t(1));
    TEST_CHECK(!active->cancel());
    TEST_CHECK(!active->refresh());
    for (auto& cb : callbacks) cb();
    TEST_CHECK_EQ(called, 1);
    auto owner = std::make_shared<int>(1);
    timers.addConditionTimer(0, [&] { ++called; }, owner);
    owner.reset();
    callbacks.clear();
    timers.collectExpired(callbacks);
    for (auto& cb : callbacks) cb();
    TEST_CHECK_EQ(called, 1);
    TEST_CHECK(!timers.hasTimer());
    auto cancelled = timers.addTimer(10000, [&] { ++called; });
    TEST_CHECK(cancelled->cancel());
    TEST_CHECK(!cancelled->cancel());
    TEST_CHECK(!cancelled->refresh());
}

static void cross_thread_stack() {
    const size_t size = 1024 * 1024;
    void* stack = BxStackAllocator::Alloc(size);
    require(stack != nullptr, "stack allocation");
    auto before = BxStackAllocator::Stats();
    std::thread worker([&] { BxStackAllocator::Dealloc(stack, size); });
    worker.join();
    auto after = BxStackAllocator::Stats();
    TEST_CHECK_EQ(after.munmaps - before.munmaps, uint64_t(1));
}

static void config_contracts() {
    auto value = BxConfig::Lookup<int>("kernel.contract.value", 1);
    TEST_CHECK(!BxConfig::Lookup<std::string>("kernel.contract.value", "bad"));
    int called = 0;
    uint64_t listener = 0;
    listener = value->addListener([&](const int& old, const int& next) {
        TEST_CHECK_EQ(old, 1);
        TEST_CHECK_EQ(value->getValue(), next);
        ++called;
        value->delListener(listener);
    });
    value->setValue(2);
    value->setValue(2);
    value->setValue(3);
    TEST_CHECK_EQ(called, 1);
    TEST_CHECK(!value->fromString("not-an-integer"));
    TEST_CHECK_EQ(value->getValue(), 3);
}

static void nonblocking_message() {
    BxIoManager iom(1, "message-flags", false, bronx_test::schedulerMode());
    std::atomic<bool> done{false};
    require(iom.post([&] {
        int pair[2];
        require(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "message socketpair");
        auto ctx = FdMgr::GetInstance()->get(pair[0], true);
        ctx->setTimeout(SO_RCVTIMEO, 30);
        ctx->setTimeout(SO_SNDTIMEO, 30);
        char byte = 0;
        iovec iov{&byte, 1};
        msghdr message{};
        message.msg_iov = &iov;
        message.msg_iovlen = 1;
        auto check = [](ssize_t result) {
            const auto error = GetFiberErrno();
            TEST_CHECK(result == -1 && (error == EAGAIN || error == EWOULDBLOCK));
        };
        check(::recv(pair[0], &byte, 1, MSG_DONTWAIT));
        check(::recvfrom(pair[0], &byte, 1, MSG_DONTWAIT, nullptr, nullptr));
        check(::recvmsg(pair[0], &message, MSG_DONTWAIT));
        std::array<char, 4096> fill{};
        while (send_f(pair[0], fill.data(), fill.size(), MSG_DONTWAIT | MSG_NOSIGNAL) > 0) {}
        check(::send(pair[0], &byte, 1, MSG_DONTWAIT | MSG_NOSIGNAL));
        check(::sendto(pair[0], &byte, 1, MSG_DONTWAIT | MSG_NOSIGNAL, nullptr, 0));
        check(::sendmsg(pair[0], &message, MSG_DONTWAIT | MSG_NOSIGNAL));
        TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(0));
        ::close(pair[0]);
        ::close(pair[1]);
        done = true;
    }), "message post");
    await([&] { return done.load(); }, "message flag completed");
}

int main(int argc, char** argv) {
    const Case cases[]{{"fd", fd_contracts}, {"timer", timer_contracts},
        {"cross-thread-stack", cross_thread_stack}, {"config", config_contracts},
        {"nonblocking-message", nonblocking_message}};
    return run(argc, argv, cases);
}
