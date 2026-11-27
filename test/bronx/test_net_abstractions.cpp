#include "lifecycle_test_util.h"
#include "sock_stream.h"
#include "tcp_listener.h"
#include <climits>
#include <filesystem>
#include <poll.h>
#include <thread>

using namespace bronx;
using lifecycle_test::require;
using lifecycle_test::await;

namespace {
struct Fd {
    int value = -1;
    explicit Fd(int fd = -1) : value(fd) {}
    ~Fd() { if (value >= 0) ::close(value); }
    Fd(const Fd&) = delete;
};

int connectNative(BxAddress::ptr addr) {
    int fd = ::socket(addr->getFamily(), SOCK_STREAM, 0);
    require(fd >= 0, "client socket");
    timeval timeout{3, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    require(::connect(fd, addr->getAddr(), addr->getAddrLen()) == 0, "client connect");
    return fd;
}

struct Pair {
    BxSocket::ptr listener = BxSocket::MakeTcpSocket();
    Fd peer;
    BxSocket::ptr socket;
    Pair() {
        require(listener->bind(BxIpAddress::Create("127.0.0.1", 0)), "pair bind");
        require(listener->listen(), "pair listen");
        peer.value = connectNative(listener->getLocalAddress());
        pollfd p{listener->getSocket(), POLLIN, 0};
        require(::poll(&p, 1, 3000) == 1, "pair accept ready");
        socket = listener->accept();
        require(bool(socket), "pair accept");
        socket->setRecvTimeout(2000);
        socket->setSendTimeout(2000);
        listener->close();
    }
};

void sendAll(int fd, const std::string& value) {
    size_t offset = 0;
    while (offset < value.size()) {
        auto n = ::send(fd, value.data() + offset, value.size() - offset, MSG_NOSIGNAL);
        require(n > 0, "native send");
        offset += n;
    }
}
std::string receive(int fd, size_t size) {
    std::string value(size, '\0');
    size_t offset = 0;
    while (offset < size) {
        auto n = ::recv(fd, value.data() + offset, size - offset, 0);
        require(n > 0, "native receive");
        offset += n;
    }
    return value;
}

void streamBoundaries() {
    Pair pair;
    BxIoManager io(1, "stream", false, bronx_test::schedulerMode());
    std::atomic<bool> done{false};
    std::string payload(IOV_MAX + 37, 'x');
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = char('a' + i % 26);
    io.post([&] {
        BxSocketStream stream(pair.socket, false);
        char prefix[8]{};
        TEST_CHECK_EQ(stream.readExact(prefix, 8), 8);
        TEST_CHECK(std::string(prefix, 8) == "abcdefgh");
        auto bytes = std::make_shared<BxByteArray>(1);
        TEST_CHECK_EQ(stream.readExact(bytes, payload.size()), int(payload.size()));
        TEST_CHECK_EQ(bytes->getPosition(), payload.size());
        bytes->setPosition(0);
        TEST_CHECK(bytes->toString() == payload);
        TEST_CHECK_EQ(stream.writeExact(bytes, payload.size()), int(payload.size()));
        TEST_CHECK_EQ(bytes->getPosition(), payload.size());
        TEST_CHECK_EQ(stream.write(bytes, 1), 0);
        TEST_CHECK_EQ(stream.readExact(prefix, 0), 0);
        TEST_CHECK_EQ(stream.writeExact(prefix, 0), 0);
        done = true;
    });
    await([&] { return io.getPendingEventCount() == 1; }, "readExact did not park");
    sendAll(pair.peer.value, "abc");
    sendAll(pair.peer.value, "defgh" + payload);
    TEST_CHECK(receive(pair.peer.value, payload.size()) == payload);
    await([&] { return done.load(); }, "stream completion");
    io.stop();
    TEST_CHECK(pair.socket->isConnected());
    { BxSocketStream borrowed(pair.socket, false); }
    TEST_CHECK(pair.socket->isValid());
    { BxSocketStream owner(pair.socket, true); }
    TEST_CHECK(!pair.socket->isValid());
    TEST_CHECK(pair.socket->close());
    Pair explicitClose;
    BxSocketStream borrowed(explicitClose.socket, false);
    borrowed.close();
    TEST_CHECK(!explicitClose.socket->isValid());
}

void partialTerminal() {
    for (int terminal = 0; terminal < 3; ++terminal) {
        Pair pair;
        BxIoManager io(1, "partial", false, bronx_test::schedulerMode());
        if (terminal == 1) pair.socket->setRecvTimeout(40);
        auto bytes = std::make_shared<BxByteArray>(1);
        std::atomic<int> result{99}, error{0};
        std::atomic<bool> done{false};
        sendAll(pair.peer.value, "abc");
        io.post([&] {
            BxSocketStream stream(pair.socket, false);
            result = stream.readExact(bytes, 8);
            error = GetFiberErrno();
            done = true;
        });
        await([&] { return io.getPendingEventCount() == 1; }, "partial read did not park");
        if (terminal == 0) require(::shutdown(pair.peer.value, SHUT_WR) == 0, "peer EOF");
        if (terminal == 2) require(pair.socket->abortRead(), "cancel partial read");
        await([&] { return done.load(); }, "partial terminal completion");
        TEST_CHECK_EQ(result.load(), terminal == 0 ? 0 : -1);
        if (terminal) TEST_CHECK_EQ(error.load(), terminal == 1 ? ETIMEDOUT : ECANCELED);
        TEST_CHECK_EQ(bytes->getPosition(), size_t(3));
        bytes->setPosition(0);
        TEST_CHECK(bytes->toString() == "abc");
        io.stop();
        TEST_CHECK_EQ(io.getPendingEventCount(), size_t(0));
    }
}

void slowReader() {
    Pair pair;
    int small = 4096;
    require(pair.socket->setOption(SOL_SOCKET, SO_SNDBUF, small), "small send buffer");
    BxIoManager io(1, "slow-reader", false, bronx_test::schedulerMode());
    std::string payload(512 * 1024, 'z');
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = char(i % 127);
    std::atomic<bool> done{false};
    std::atomic<int> ticks{0};
    auto timer = io.addTimer(1, [&] { ++ticks; }, true);
    io.post([&] {
        BxSocketStream stream(pair.socket, false);
        TEST_CHECK_EQ(stream.writeExact(payload.data(), payload.size()), int(payload.size()));
        done = true;
    });
    await([&] { return io.getPendingEventCount() == 1 && ticks > 2; }, "write wait blocked worker");
    TEST_CHECK(!done.load());
    TEST_CHECK(receive(pair.peer.value, payload.size()) == payload);
    await([&] { return done.load(); }, "writeExact did not complete");
    timer->cancel();
    io.stop();
}

class Echo : public BxTcpServer {
public:
    Echo(BxIoManager* io, BxIoManager* accept) : BxTcpServer(io, accept), io_(io) {}
    std::atomic<int> opened{0}, closed{0};
private:
    void onConnectionOpen(uint64_t, BxSocket::ptr client) override {
        TEST_CHECK(BxIoManager::Current() == io_);
        TEST_CHECK(client->isConnected());
        TEST_CHECK(!getConnections().empty());
        ++opened;
    }
    void onConnection(BxSocket::ptr client) override {
        BxSocketStream stream(client, false);
        char data[8];
        if (stream.readExact(data, 8) == 8) TEST_CHECK_EQ(stream.writeExact(data, 8), 8);
    }
    void onConnectionClose(uint64_t, BxSocket::ptr client, std::exception_ptr error) override {
        TEST_CHECK(!error);
        TEST_CHECK(!client->isValid());
        TEST_CHECK(!getConnections().empty());
        usleep(1000);
        ++closed;
    }
    BxIoManager* io_;
};

void separateManagers() {
    auto selected = bronx_test::schedulerMode();
    auto other = selected == BxScheduler::Mode::SharedFifo
        ? BxScheduler::Mode::WorkStealing : BxScheduler::Mode::SharedFifo;
    BxIoManager io(2, "serve", false, selected), accept(1, "accept", false, other);
    auto server = std::make_shared<Echo>(&io, &accept);
    TEST_CHECK(!server->start());
    for (int i = 1; i <= 8; ++i) {
        require(server->bind(BxIpAddress::Create("127.0.0.1", 0)), "restart bind");
        require(server->start() && server->start(), "restart/idempotent start");
        Fd peer(connectNative(server->getSocks()[0]->getLocalAddress()));
        sendAll(peer.value, "abcdefgh");
        TEST_CHECK(receive(peer.value, 8) == "abcdefgh");
        server->drain();
        require(server->waitDrain(2000), "restart drain");
        TEST_CHECK_EQ(server->opened.load(), i);
        TEST_CHECK_EQ(server->closed.load(), i);
        TEST_CHECK_EQ(server->getStats().closedTotal, uint64_t(i));
        TEST_CHECK(server->getConnections().empty());
        TEST_CHECK(server->getSocks().empty());
        server->stop();
        server->stop();
    }
    accept.stop();
    require(server->bind(BxIpAddress::Create("127.0.0.1", 0)), "rejected start bind");
    TEST_CHECK(!server->start());
    TEST_CHECK(server->getSocks().empty());
    TEST_CHECK(server->waitDrain(100));
    io.stop();
}

void rejectedDispatch() {
    BxIoManager io(1, "closed", false, bronx_test::schedulerMode());
    BxIoManager accept(1, "live-accept", false, bronx_test::schedulerMode());
    io.stop();
    auto server = std::make_shared<Echo>(&io, &accept);
    require(server->bind(BxIpAddress::Create("127.0.0.1", 0)) && server->start(), "dispatch start");
    Fd peer(connectNative(server->getSocks()[0]->getLocalAddress()));
    await([&] { return server->getStats().closedTotal == 1; }, "rejected dispatch leaked connection");
    TEST_CHECK_EQ(server->opened.load(), 0);
    TEST_CHECK(server->getConnections().empty());
    server->stop();
    TEST_CHECK(server->waitDrain(1000));
    accept.stop();
}
}

int main() {
    (void)BxFiber::Current();
    const auto alive = BxFiber::AliveCount();
    const auto fds = std::distance(std::filesystem::directory_iterator("/proc/self/fd"), {});
    streamBoundaries();
    partialTerminal();
    slowReader();
    separateManagers();
    rejectedDispatch();
    TEST_CHECK_EQ(BxFiber::AliveCount(), alive);
    TEST_CHECK_EQ(std::distance(std::filesystem::directory_iterator("/proc/self/fd"), {}), fds);
    return TEST_SUMMARY();
}
