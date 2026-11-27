#include "reactor.h"
#include "../scheduler_test_mode.h"
#include "fd_context.h"
#include "util.h"
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

static uint64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void require(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "%s\n", what); std::abort(); }
}
int main(int argc, char** argv) {
    const bool waitBeforeStop = argc > 1 && std::string(argv[1]) == "wait";
    const auto begin = nowUs();
    int sockets[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair");
    auto ctx = bronx::FdMgr::GetInstance()->get(sockets[0], true);
    std::array<int, 2> workers{};
    std::barrier ready(3);
    std::atomic<bool> entered{false};
    std::atomic<uint64_t> resumedAt{0};
    int result = 0, error = 0, resumedOn = 0;
    bronx::BxIoManager iom(2, "", false, bronx_test::schedulerMode());
    const auto constructed = nowUs();
    for (int i = 0; i < 2; ++i) iom.post([&, i] {
        workers[i] = bronx::GetThreadId();
        ready.arrive_and_wait();
    });
    ready.arrive_and_wait();
    const auto readyAt = nowUs();
    auto fiber = std::make_shared<bronx::BxFiber>([&] {
        char byte;
        entered = true;
        result = recv(sockets[0], &byte, 1, 0);
        error = errno;
        resumedOn = bronx::GetThreadId();
        resumedAt = nowUs();
    });
    const auto posted = nowUs();
    iom.post(fiber, workers[0]);
    while (!entered || fiber->getState() != bronx::BxFiber::SUSPENDED) {
        require(nowUs() - posted < 2000000, "initial park timeout");
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    const auto parked = nowUs();
    require(iom.dropEvent(sockets[0], bronx::BxIoManager::EV_IN), "drop wait");
    ctx->bumpCancelGen(false);
    const auto cancelled = nowUs();
    iom.post(fiber, workers[1]);
    if (waitBeforeStop) {
        while (!resumedAt.load()) {
            require(nowUs() - cancelled < 1000000, "cancel resume timeout before stop");
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
    iom.stop();
    const auto stopped = nowUs();
    require(result == -1 && error == ECANCELED && resumedOn == workers[1], "cancellation result or target");
    std::printf("CANCEL construct_us=%lu ready_us=%lu park_us=%lu resume_us=%lu exit_after_resume_us=%lu total_us=%lu\n",
        constructed - begin, readyAt - constructed, parked - posted,
        resumedAt.load() - cancelled, stopped - resumedAt.load(), stopped - begin);
    bronx::FdMgr::GetInstance()->del(sockets[0]);
    close(sockets[0]);
    close(sockets[1]);
}
