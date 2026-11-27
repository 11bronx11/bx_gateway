#include "lifecycle_test_util.h"
#include "tcp_listener.h"
#include "task_queue.h"
#include "sock_stream.h"
#include <sys/eventfd.h>
#include <netinet/in.h>
#include <algorithm>

using namespace bronx;
using namespace lifecycle_test;

namespace {
struct Client {
    int fd = -1;
    explicit Client(uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        require(fd >= 0, "client socket");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        require(::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
                "client connect");
    }
    ~Client() { if (fd >= 0) ::close(fd); }
};

uint16_t port(const BxSocket::ptr& socket) {
    return std::dynamic_pointer_cast<BxIpAddress>(socket->getLocalAddress())->getPort();
}

class ObservedServer : public BxTcpServer {
public:
    using BxTcpServer::BxTcpServer;
    int failure = 0;
    std::atomic<int> opened{0}, handled{0}, closed{0};
    std::atomic<bool> closeEntered{false}, closeDone{false};
protected:
    void checkRecord(uint64_t id) {
        auto records = getConnections();
        require(std::any_of(records.begin(), records.end(), [id](const auto& entry) {
            return entry.id == id && !entry.socket.expired();
        }), "hook could not query its live record");
        require(getStats().activeConnections >= 1, "hook missing active count");
    }
    void onConnectionOpen(uint64_t id, BxSocket::ptr) override {
        checkRecord(id);
        ++opened;
        if (failure == 1) throw std::runtime_error("open probe");
    }
    void onConnection(BxSocket::ptr socket) override {
        ++handled;
        if (failure == 2) throw std::runtime_error("handler probe");
        char value;
        socket->recv(&value, 1);
    }
    void onConnectionClose(uint64_t id, BxSocket::ptr socket, std::exception_ptr error) override {
        checkRecord(id);
        require(!socket->isValid(), "close hook observed an open socket");
        require(bool(error) == (failure == 1 || failure == 2), "wrong close error");
        closeEntered = true;
        ::usleep(30000);
        ++closed;
        closeDone = true;
        if (failure == 3) throw std::runtime_error("close probe");
    }
};

void connection_hooks() {
    auto empty = std::make_shared<ObservedServer>(nullptr, nullptr);
    TEST_CHECK(empty->waitDrain(1));
    BxIoManager iom(2, "hooks", false, bronx_test::schedulerMode());
    for (int failure = 0; failure <= 3; ++failure) {
        auto server = std::make_shared<ObservedServer>(&iom, &iom);
        server->failure = failure;
        require(!server->start(), "start without listeners succeeded");
        require(server->bind(BxAddress::LookupAny("127.0.0.1:0")), "server bind");
        const auto listenPort = port(server->getSocks().front());
        require(server->start(), "server start");
        Client client(listenPort);
        await([&] { return server->opened == 1; }, "open hook missing");
        if (failure == 0 || failure == 3) {
            await([&] { return server->handled == 1; }, "handler missing");
            server->drain(1000);
        } else {
            server->stop();
        }
        require(server->waitDrain(2000), "exception prevented drain");
        TEST_CHECK(server->closeDone.load());
        TEST_CHECK_EQ(server->closed.load(), 1);
        TEST_CHECK_EQ(server->handled.load(), failure == 1 ? 0 : 1);
        TEST_CHECK(server->getConnections().empty());
        TEST_CHECK_EQ(server->getStats().closedTotal, uint64_t(1));
        server->stop();
    }
}

void concurrent_admission() {
    BxIoManager iom(4, "admission", false, bronx_test::schedulerMode());
    auto server = std::make_shared<ObservedServer>(&iom, &iom);
    TcpServerOptions options;
    options.maxConnections = 1;
    server->setOptions(options);
    require(server->bind(BxAddress::LookupAny("127.0.0.1:0")), "bind first listener");
    require(server->bind(BxAddress::LookupAny("127.0.0.1:0")), "bind second listener");
    const auto sockets = server->getSocks();
    require(server->start(), "start listeners");
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < 16; ++i) clients.push_back(std::make_unique<Client>(port(sockets[i % 2])));
    await([&] { return server->getStats().acceptedTotal == 16; }, "accept did not finish");
    TEST_CHECK_EQ(server->getActiveConnectionCount(), size_t(1));
    TEST_CHECK_EQ(server->getConnections().size(), size_t(1));
    std::barrier gate(3);
    std::thread first([&] { gate.arrive_and_wait(); server->stop(); });
    std::thread second([&] { gate.arrive_and_wait(); server->drain(1000); });
    gate.arrive_and_wait();
    first.join();
    second.join();
    TEST_CHECK(server->waitDrain(2000));
    TEST_CHECK(server->getConnections().empty());
    TEST_CHECK_EQ(server->getStats().rejectedTotal, uint64_t(15));
    TEST_CHECK_EQ(server->opened.load(), 1);
    TEST_CHECK_EQ(server->closed.load(), 1);
    std::atomic<bool> guarded{false};
    iom.post([&] {
        try { server->waitDrain(); }
        catch (const std::logic_error&) { guarded = true; }
    });
    await([&] { return guarded.load(); }, "worker waitDrain was not rejected");
}

void reactor_registration() {
    BxIoManager iom(2, "registration", false, bronx_test::schedulerMode());
    BxIoManager other(1, "other", false, bronx_test::schedulerMode());
    const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    require(fd >= 0, "eventfd");
    auto ctx = FdMgr::GetInstance()->get(fd, true);
    std::atomic<int> called{0};
    auto callback = [&] { require(BxIoManager::Current() == &iom, "wrong callback scheduler"); ++called; };
    TEST_CHECK(iom.armEvent(fd, BxIoManager::EV_IN) == -1 && GetFiberErrno() == EINVAL);
    TEST_CHECK(iom.armEvent(fd, BxIoManager::EV_NONE, callback) == -1 && GetFiberErrno() == EINVAL);
    TEST_CHECK_EQ(iom.armEvent(fd, BxIoManager::EV_IN, callback), 0);
    TEST_CHECK(iom.armEvent(fd, BxIoManager::EV_IN, callback) == -1 && GetFiberErrno() == EEXIST);
    TEST_CHECK(other.armEvent(fd, BxIoManager::EV_OUT, [] {}) == -1 && GetFiberErrno() == EBUSY);
    TEST_CHECK_EQ(iom.getPendingEventCount(), size_t(1));
    ::close(fd);
    await([&] { return called == 1; }, "management-thread close lost callback");
    TEST_CHECK(ctx->isClose());
    TEST_CHECK(!ctx->getIOManager());
    iom.stop();
    const int late = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    TEST_CHECK(iom.armEvent(late, BxIoManager::EV_IN, callback) == -1 && GetFiberErrno() == ECANCELED);
    ::close(late);
}

void scope_shutdown() {
    BxIoManager iom(2, "scope-close", false, bronx_test::schedulerMode());
    auto scope = MakeTaskScope(&iom);
    auto queue = scope->createQueue(8, 2);
    std::atomic<int> completed{0};
    for (int i = 0; i < 8; ++i) require(queue->submit([&] { ::usleep(2000); ++completed; }), "submit");
    std::atomic<bool> stopped{false};
    std::thread stopper([&] { iom.stop(); stopped = true; });
    await([&] { return scope->closed(); }, "scope was not closed");
    TEST_CHECK(!iom.createTaskScope());
    TEST_CHECK(!MakeTaskScope(&iom));
    TEST_CHECK(!scope->createQueue(1, 1));
    await([&] { return stopped.load(); }, "scope stop did not join");
    stopper.join();
    TEST_CHECK_EQ(completed.load(), 8);
    TEST_CHECK_EQ(queue->accepted(), queue->completed());
    TEST_CHECK(queue->join());
    auto unmanaged = std::make_shared<TaskScope>(&iom);
    auto rejected = unmanaged->createQueue(1, 2);
    TEST_CHECK(rejected->closed());
    TEST_CHECK(rejected->join());
}

void fragmented_stream() {
    class StreamServer : public BxTcpServer {
    public:
        using BxTcpServer::BxTcpServer;
        std::atomic<bool> completed{false};
    protected:
        void onConnection(BxSocket::ptr client) override {
            BxSocketStream stream(client);
            auto bytes = std::make_shared<BxByteArray>(1);
            require(stream.readExact(bytes, 1100) == 1100, "fragmented stream read");
            bytes->setPosition(0);
            require(stream.writeExact(bytes, 1100) == 1100, "fragmented stream write");
            completed = true;
        }
    };
    BxIoManager iom(2, "stream", false, bronx_test::schedulerMode());
    auto server = std::make_shared<StreamServer>(&iom, &iom);
    require(server->bind(BxAddress::LookupAny("127.0.0.1:0")), "stream bind");
    const auto listenPort = port(server->getSocks().front());
    require(server->start(), "stream start");
    Client client(listenPort);
    timeval timeout{2, 0};
    ::setsockopt(client.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    const std::string expected(1100, 'x');
    require(::send(client.fd, expected.data(), expected.size(), 0) == 1100, "stream client send");
    std::string received(1100, '\0');
    size_t offset = 0;
    while (offset < received.size()) {
        const auto size = ::recv(client.fd, received.data() + offset, received.size() - offset, 0);
        require(size > 0, "stream client recv");
        offset += size;
    }
    await([&] { return server->completed.load(); }, "stream handler completion");
    server->stop();
    TEST_CHECK(server->waitDrain(2000));
    TEST_CHECK(received == expected);
}
}

int main(int argc, char** argv) {
    const Case cases[]{{"connection-hooks", connection_hooks},
                       {"concurrent-admission", concurrent_admission},
                       {"reactor-registration", reactor_registration},
                       {"scope-shutdown", scope_shutdown},
                       {"fragmented-stream", fragmented_stream}};
    return run(argc, argv, cases);
}
