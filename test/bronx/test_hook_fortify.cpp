#include "scheduler_test_mode.h"
#include "fd_context.h"
#include "reactor.h"
#include "test_util.h"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__GLIBC__)
extern "C" {
ssize_t __read_chk(int, void*, size_t, size_t);
ssize_t __recv_chk(int, void*, size_t, size_t, int);
ssize_t __recvfrom_chk(int, void*, size_t, size_t, int, sockaddr*, socklen_t*);
}

using CheckedRead = ssize_t (*)(int, void*, size_t, size_t);

static void test_bounds(CheckedRead read_checked) {
    const pid_t child = fork();
    if(child == 0) {
        const rlimit limit{0, 0};
        if(setrlimit(RLIMIT_CORE, &limit) != 0) _exit(2);
        char buffer[4];
        read_checked(-1, buffer, 8, sizeof(buffer));
        _exit(1);
    }
    TEST_CHECK(child > 0);
    if(child < 0) return;
    int status = 0;
    pid_t got;
    do {
        got = waitpid(child, &status, 0);
    } while(got < 0 && errno == EINTR);
    TEST_CHECK_EQ(got, child);
    TEST_CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}

static void test_hooked_read(CheckedRead read_checked) {
    int sockets[2];
    const int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sockets);
    TEST_CHECK_EQ(rc, 0);
    if(rc != 0) return;
    bronx::FdMgr::GetInstance()->get(sockets[0], true);
    bronx::FdMgr::GetInstance()->get(sockets[1], true);
    char buffer[8]{};
    int received = 0;
    int written = 0;
    {
        bronx::BxIoManager iom(2, "", false, bronx_test::schedulerMode());
        iom.post([&] {
            while(received < 8) {
                const auto remaining = sizeof(buffer) - received;
                const auto n = read_checked(sockets[0], buffer + received, remaining, remaining);
                if(n <= 0) break;
                received += n;
            }
        });
        iom.post([&] {
            usleep(1000);
            written += write(sockets[1], "1234", 4);
            usleep(1000);
            written += write(sockets[1], "5678", 4);
        });
    }
    TEST_CHECK_EQ(written, 8);
    TEST_CHECK_EQ(received, 8);
    TEST_CHECK(std::memcmp(buffer, "12345678", 8) == 0);
    bronx::FdMgr::GetInstance()->del(sockets[0]);
    bronx::FdMgr::GetInstance()->del(sockets[1]);
    close(sockets[0]);
    close(sockets[1]);
}
#endif

int main() {
#if defined(__GLIBC__)
    const CheckedRead readers[] = {
        __read_chk,
        [](int fd, void* buf, size_t n, size_t size) {
            return __recv_chk(fd, buf, n, size, 0);
        },
        [](int fd, void* buf, size_t n, size_t size) {
            return __recvfrom_chk(fd, buf, n, size, 0, nullptr, nullptr);
        }
    };
    for(auto reader : readers) test_bounds(reader);
    for(auto reader : readers) test_hooked_read(reader);
#endif
    return TEST_SUMMARY();
}
