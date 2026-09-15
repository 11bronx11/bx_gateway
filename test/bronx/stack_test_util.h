#pragma once

#include "stack_pool.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <limits>
#include <thread>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace stack_test {

struct Probe {
    uintptr_t low = std::numeric_limits<uintptr_t>::max();
    uintptr_t high = 0;
    size_t touched = 0;
    bool intact = true;
    bool descending = true;
};

// Volatile writes plus post-recursion reads keep every frame alive under -O2.
[[gnu::noinline]] inline void deepStack(int frames, Probe& probe,
                                      const std::function<void()>& leaf) {
    volatile unsigned char bytes[4096];
    const uintptr_t address = reinterpret_cast<uintptr_t>(&bytes[0]);
    probe.descending &= address < probe.low;
    probe.low = address;
    if(address > probe.high) probe.high = address;
    probe.touched += sizeof(bytes);
    for(size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (frames + i) % 251;
    if(frames > 1) deepStack(frames - 1, probe, leaf);
    else leaf();
    for(size_t i = 0; i < sizeof(bytes); ++i) {
        probe.intact &= bytes[i] == (frames + i) % 251;
    }
}

struct Stack {
    explicit Stack(size_t bytes) : size(bytes), base(bronx::BxStackAllocator::Alloc(bytes)) {}
    ~Stack() { bronx::BxStackAllocator::Dealloc(base, size); }
    Stack(const Stack&) = delete;
    Stack& operator=(const Stack&) = delete;

    size_t size;
    void* base;
};

class Child {
public:
    explicit Child(pid_t pid) : pid_(pid) {}
    ~Child() {
        if(pid_ > 0) {
            ::kill(pid_, SIGKILL);
            while(::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    int wait(std::chrono::seconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while(pid_ > 0 && std::chrono::steady_clock::now() < deadline) {
            int status = 0;
            const pid_t result = ::waitpid(pid_, &status, WNOHANG);
            if(result == pid_) {
                pid_ = -1;
                return status;
            }
            if(result < 0 && errno != EINTR) {
                if(errno == ECHILD) pid_ = -1;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return -1;
    }

private:
    pid_t pid_;
};

// Fork only from the single-threaded test driver. The parent always reaps the child.
template<class Fn>
int runChild(Fn fn, std::chrono::seconds timeout = std::chrono::seconds(30)) {
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if(pid == 0) {
        const rlimit no_core{0, 0};
        if(::setrlimit(RLIMIT_CORE, &no_core) != 0) ::_exit(120);
        // Also suppress piped core handlers, which may ignore RLIMIT_CORE.
        if(::prctl(PR_SET_DUMPABLE, 0) != 0) ::_exit(121);
        ::signal(SIGSEGV, SIG_DFL);
        ::signal(SIGABRT, SIG_DFL);
        const int result = fn();
        std::fflush(nullptr);
        ::_exit(result);
    }
    if(pid < 0) return -1;
    Child child(pid);
    const int status = child.wait(timeout);
    if(status == -1) std::fprintf(stderr, "stack test child failed or exceeded deadline\n");
    return status;
}

inline bool exited(int status, int code = 0) {
    return status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == code;
}

inline bool signaled(int status, int signal) {
    return status >= 0 && WIFSIGNALED(status) && WTERMSIG(status) == signal;
}

} // namespace stack_test
