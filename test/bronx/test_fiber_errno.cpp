#include "scheduler_test_mode.h"
#include "fd_context.h"
#include "fiber.h"
#include "io_hook.h"
#include "net_socket.h"
#include "reactor.h"
#include "sock_stream.h"
#include "tcp_listener.h"
#include "test_util.h"
#include "util.h"

#include <array>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <cstdlib>
#include <functional>
#include <thread>
#include <netinet/in.h>
#include <sys/socket.h>

namespace {

void require(bool ok, const char* what) {
    TEST_CHECK_MSG(ok, what);
    if(!ok) std::abort();
}

template<class Predicate>
void wait_for(Predicate ready, const char* what) {
    const auto deadline = bronx_test::now_ms() + 5000;
    while(!ready() && bronx_test::now_ms() < deadline) usleep_f(1000);
    require(ready(), what);
}

struct Fd {
    int value;
    explicit Fd(int fd) : value(fd) { require(fd >= 0, "create fd"); }
    ~Fd() { if(value >= 0) ::close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

struct Pair {
    std::array<int, 2> fd{};
    Pair() {
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, fd.data()) == 0, "socketpair");
        bronx::FdMgr::GetInstance()->get(fd[0], true);
    }
    ~Pair() { for(int f : fd) if(f >= 0) ::close(f); }
};

struct Listener {
    Fd fd{::socket(AF_INET, SOCK_STREAM, 0)};
    sockaddr_in address{};
    Listener() {
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(::bind(fd.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
                "bind ephemeral loopback port");
        socklen_t size = sizeof(address);
        require(getsockname(fd.value, reinterpret_cast<sockaddr*>(&address), &size) == 0,
                "getsockname");
    }
    void listen(int backlog = 8) { require(::listen(fd.value, backlog) == 0, "listen"); }
    const sockaddr* addr() const { return reinterpret_cast<const sockaddr*>(&address); }
};

class AcceptServer : public bronx::BxTcpServer {
public:
    using bronx::BxTcpServer::BxTcpServer;
    void acceptLoop(bronx::BxSocket::ptr) override {}
    void runAccept(bronx::BxSocket::ptr socket) { bronx::BxTcpServer::acceptLoop(socket); }
};

std::array<int, 2> workers(bronx::BxIoManager& iom) {
    std::array<int, 2> ids{};
    auto gate = std::make_shared<std::barrier<>>(3);
    for(int i = 0; i < 2; ++i) {
        iom.post([&, i, gate] {
            ids[i] = bronx::GetThreadId();
            gate->arrive_and_wait();
        });
    }
    gate->arrive_and_wait();
    require(ids[0] != ids[1], "two distinct workers");
    return ids;
}

void test_lifecycle() {
    const auto alive = bronx::BxFiber::AliveCount();
    std::thread plain([&] {
        char byte;
        TEST_CHECK_EQ(::read(-1, &byte, 1), -1);
        TEST_CHECK_EQ(errno, EBADF);
        TEST_CHECK_EQ(bronx::GetFiberErrno(), EBADF);
        bronx::SetFiberErrno(EDOM);
        TEST_CHECK_EQ(errno, EDOM);
        TEST_CHECK_EQ(bronx::GetFiberErrno(), EDOM);
        TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);

        auto root = bronx::BxFiber::Current();
        TEST_CHECK_EQ(root->getId(), 0u);
        TEST_CHECK_EQ(bronx::GetFiberErrno(), 0);
        bronx::SetFiberErrno(ERANGE);
        TEST_CHECK_EQ(errno, ERANGE);
        auto fiber = std::make_shared<bronx::BxFiber>([] {
            TEST_CHECK_EQ(bronx::GetFiberErrno(), 0);
            bronx::SetFiberErrno(EACCES);
        });
        fiber->resume();
        TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
        TEST_CHECK_EQ(bronx::GetFiberErrno(), ERANGE);
        fiber->reset([] { TEST_CHECK_EQ(bronx::GetFiberErrno(), 0); });
        fiber->resume();
        TEST_CHECK_EQ(fiber->getState(), bronx::BxFiber::FINISHED);
        TEST_CHECK_EQ(bronx::GetFiberErrno(), ERANGE);
    });
    plain.join();
    TEST_CHECK_EQ(bronx::BxFiber::AliveCount(), alive);
}

void test_isolation(bronx::BxIoManager& iom, const std::array<int, 2>& ids) {
    constexpr int rounds = 256;
    std::atomic<int> done{0};
    std::atomic<int> migrations{0};
    for(int index = 0; index < 2; ++index) {
        iom.post([&, index] {
            auto self = bronx::BxFiber::Current();
            const int error = index ? ENOSPC : EACCES;
            bronx::SetFiberErrno(error);
            TEST_CHECK_EQ(errno, error);
            for(int round = 0; round < rounds; ++round) {
                const int from = bronx::GetThreadId();
                const int to = from == ids[0] ? ids[1] : ids[0];
                iom.post(self, to);
                self->yield();
                TEST_CHECK_EQ(bronx::GetThreadId(), to);
                TEST_CHECK_EQ(bronx::GetFiberErrno(), error);
                ++migrations;
            }
            ++done;
        }, ids[index]);
    }
    wait_for([&] { return done == 2; }, "errno isolation completed");
    TEST_CHECK_EQ(migrations.load(), 2 * rounds);
    BRONX_LOG_INFO(BRONX_LOG_ROOT()) << "errno isolation: " << migrations << " forced migrations";
}

// Occupy the originating worker only after the operation yields. Real epoll/timer
// wakeups must then resume it on the other worker; no fabricated event or errno.
void check_io(bronx::BxIoManager& iom, const std::array<int, 2>& ids,
              const char* name, const std::function<int()>& operation, int expected,
              bool suspends, const std::function<void()>& trigger = {}) {
    std::atomic<bool> blocked{false}, release{false}, returned{false}, done{false};
    int result = 0, libc_error = 0, fiber_error = 0, later_error = 0;
    int before = 0, after = 0, later = 0;
    iom.post([&] {
        auto self = bronx::BxFiber::Current();
        if(suspends) {
            iom.post([&] {
                bronx::SetFiberErrno(ENOSPC);
                blocked = true;
                release.wait(false);
            }, ids[0]);
        }
        before = bronx::GetThreadId();
        result = operation();
        libc_error = errno;
        fiber_error = bronx::GetFiberErrno();
        after = bronx::GetThreadId();
        returned = true;
        iom.post(self, suspends ? ids[0] : ids[1]);
        self->yield();
        later_error = bronx::GetFiberErrno();
        later = bronx::GetThreadId();
        done = true;
    }, ids[0]);

    if(suspends) wait_for([&] { return blocked.load(); }, "origin worker parked");
    if(trigger) trigger();
    wait_for([&] { return returned.load(); }, name);
    release = true;
    release.notify_one();
    wait_for([&] { return done.load(); }, "post-I/O migration completed");
    TEST_CHECK_EQ(result, -1);
    TEST_CHECK_EQ(libc_error, expected);
    TEST_CHECK_EQ(fiber_error, expected);
    TEST_CHECK_EQ(later_error, expected);
    TEST_CHECK_EQ(before, ids[0]);
    TEST_CHECK_EQ(after, suspends ? ids[1] : ids[0]);
    TEST_CHECK_EQ(later, suspends ? ids[0] : ids[1]);
    TEST_CHECK_EQ(iom.getPendingEventCount(), 0u);
    BRONX_LOG_INFO(BRONX_LOG_ROOT()) << name << ": workers=" << before << "," << after
        << "," << later << " result=" << result << " errno=" << libc_error
        << " fiber_errno=" << fiber_error << " after_yield=" << later_error;
}

void test_read_errors(bronx::BxIoManager& iom, const std::array<int, 2>& ids) {
    for(bool use_read : {false, true}) {
        Pair pair;
        bronx::FdMgr::GetInstance()->get(pair.fd[0])->setTimeout(SO_RCVTIMEO, 40);
        check_io(iom, ids, use_read ? "read timeout" : "recv timeout", [&] {
            char byte;
            return use_read ? ::read(pair.fd[0], &byte, 1) : ::recv(pair.fd[0], &byte, 1, 0);
        }, ETIMEDOUT, true);
    }
    for(bool close_fd : {false, true}) {
        Pair pair;
        const int fd = pair.fd[0];
        check_io(iom, ids, close_fd ? "foreign close" : "foreign abortEvent", [&] {
            char byte;
            return ::read(fd, &byte, 1);
        }, ECANCELED, true, [&] {
            if(close_fd) {
                require(::close(fd) == 0, "close waiting fd");
                pair.fd[0] = -1;
            } else {
                require(iom.abortEvent(fd, bronx::BxIoManager::EV_IN), "cancel read event");
            }
        });
    }
    {
        Pair pair;
        check_io(iom, ids, "recv EFAULT after readiness", [&] {
            return ::recv(pair.fd[0], nullptr, 1, 0);
        }, EFAULT, true, [&] {
            require(send_f(pair.fd[1], "x", 1, 0) == 1, "make socket readable");
        });
    }
    check_io(iom, ids, "unmanaged bad fd", [] {
        char byte;
        return ::read(-1, &byte, 1);
    }, EBADF, false);
    {
        Pair pair;
        bronx::FdMgr::GetInstance()->get(pair.fd[0])->setUserNonblock(true);
        check_io(iom, ids, "user nonblocking recv", [&] {
            char byte;
            return ::recv(pair.fd[0], &byte, 1, 0);
        }, EAGAIN, false);
    }
    check_io(iom, ids, "armEvent invalid fd", [&] {
        return iom.armEvent(-1, bronx::BxIoManager::EV_IN);
    }, EBADF, false);
    {
        Fd file(::open("/dev/null", O_RDONLY));
        check_io(iom, ids, "armEvent epoll failure", [&] {
            return iom.armEvent(file.value, bronx::BxIoManager::EV_IN);
        }, EPERM, false);
    }
}

void test_connect_errors(bronx::BxIoManager& iom, const std::array<int, 2>& ids) {
    {
        Listener target;
        Fd client(::socket(AF_INET, SOCK_STREAM, 0));
        bronx::FdMgr::GetInstance()->get(client.value, true);
        check_io(iom, ids, "connect immediate EINVAL", [&] {
            return connect_with_timeout(client.value, target.addr(), 1, 1000);
        }, EINVAL, false);
        check_io(iom, ids, "connect SO_ERROR refusal", [&] {
            return connect_with_timeout(client.value, target.addr(), sizeof(target.address), 1000);
        }, ECONNREFUSED, true);
    }
    for(bool cancel : {false, true}) {
        Listener target;
        target.listen(0);
        // Linux permits one completed connection at backlog 0. Keep it queued
        // so the next real TCP connect stays in progress without external routing.
        Fd queued(::socket(AF_INET, SOCK_STREAM, 0));
        require(::connect(queued.value, target.addr(), sizeof(target.address)) == 0,
                "fill loopback accept queue");
        Fd client(::socket(AF_INET, SOCK_STREAM, 0));
        bronx::FdMgr::GetInstance()->get(client.value, true);
        check_io(iom, ids, cancel ? "connect cancellation" : "connect timeout", [&] {
            return connect_with_timeout(client.value, target.addr(), sizeof(target.address),
                                        cancel ? uint64_t(-1) : 40);
        }, cancel ? ECANCELED : ETIMEDOUT, true, [&] {
            if(cancel) require(iom.abortAll(client.value), "cancel pending connect");
        });
    }
    for(bool explicit_timeout : {false, true}) {
        Listener target;
        auto client = bronx::BxSocket::MakeTcpSocket();
        auto address = bronx::BxIpAddress::Create("127.0.0.1", ntohs(target.address.sin_port));
        check_io(iom, ids, explicit_timeout ? "BxSocket timed connect refusal" : "BxSocket connect refusal",
                 [&] { return client->connect(address, explicit_timeout ? 1000 : uint64_t(-1)) ? 0 : -1; },
                 ECONNREFUSED, true);
        TEST_CHECK(!client->isValid());
    }
}

void test_stream_errors(bronx::BxIoManager& iom, const std::array<int, 2>& ids) {
    Listener listener;
    listener.listen();
    auto client = bronx::BxSocket::MakeTcpSocket();
    require(client->connect(bronx::BxIpAddress::Create("127.0.0.1", ntohs(listener.address.sin_port))),
            "connect stream fixture");
    Fd peer(::accept(listener.fd.value, nullptr, nullptr));
    bronx::BxSocketStream stream(client);
    client->setRecvTimeout(40);
    check_io(iom, ids, "BxSocketStream timeout", [&] {
        char byte;
        return stream.read(&byte, 1);
    }, ETIMEDOUT, true);
    stream.close();
    check_io(iom, ids, "BxSocketStream disconnected", [&] {
        char byte;
        return stream.read(&byte, 1);
    }, ENOTCONN, false);

    auto server = bronx::BxSocket::MakeTcpSocket();
    require(server->bind(bronx::BxIpAddress::Create("127.0.0.1", 0)), "bind accept fixture");
    require(server->listen(), "listen accept fixture");
    check_io(iom, ids, "BxSocket accept cancellation", [&] {
        return server->accept() ? 0 : -1;
    }, ECANCELED, true, [&] { require(server->abortAccept(), "cancel accept"); });

    auto runner = std::make_shared<AcceptServer>(&iom, &iom);
    // Bind for the server lifecycle, but drive the base accept loop explicitly
    // so check_io controls its initial worker and observes its return.
    require(runner->bind(bronx::BxIpAddress::Create("127.0.0.1", 0)), "bind accept loop runner");
    require(runner->start(), "start accept loop fixture");
    check_io(iom, ids, "BxTcpServer accept loop cancellation", [&] {
        runner->runAccept(server);
        return -1;
    }, ECANCELED, true, [&] { require(server->abortAccept(), "cancel accept loop"); });
    TEST_CHECK_EQ(runner->getStats().acceptErrors, 1u);
    TEST_CHECK(!runner->isStop());
    runner->stop();
}

void test_timeout_publication() {
    constexpr int tasks = 16, rounds = 64;
    std::atomic<int> done{0}, errors{0}, migrations{0};
    {
        bronx::BxIoManager iom(4, "", false, bronx_test::schedulerMode());
        for(int task = 0; task < tasks; ++task) {
            iom.post([&] {
                Pair pair;
                bronx::FdMgr::GetInstance()->get(pair.fd[0])->setTimeout(SO_RCVTIMEO, 0);
                for(int round = 0; round < rounds; ++round) {
                    const int from = bronx::GetThreadId();
                    char byte;
                    const int result = ::recv(pair.fd[0], &byte, 1, 0);
                    if(result != -1 || bronx::GetFiberErrno() != ETIMEDOUT) ++errors;
                    if(bronx::GetThreadId() != from) ++migrations;
                }
                ++done;
            });
        }
        wait_for([&] { return done == tasks; }, "concurrent zero-duration timeouts completed");
    }
    TEST_CHECK_EQ(errors.load(), 0);
    TEST_CHECK_EQ(done.load(), tasks);
    BRONX_LOG_INFO(BRONX_LOG_ROOT()) << "timeout publication: " << tasks * rounds
        << " real recv timeouts, " << migrations << " observed migrations";
}

} // namespace

int main() {
    test_lifecycle();
    {
        bronx::BxIoManager iom(2, "", false, bronx_test::schedulerMode());
        const auto ids = workers(iom);
        test_isolation(iom, ids);
        test_read_errors(iom, ids);
        test_connect_errors(iom, ids);
        test_stream_errors(iom, ids);
    }
    test_timeout_publication();
    return TEST_SUMMARY();
}
