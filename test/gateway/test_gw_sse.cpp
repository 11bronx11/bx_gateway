#include "test_util.h"
#include "conn.h"
#include "endpoint.h"
#include "gateway.h"
#include "io_hook.h"
#include "lb.h"
#include "middlewares/proxy.h"
#include "middlewares/stubs.h"
#include "net_socket.h"
#include "reactor.h"
#include "sse.h"
#include "ups_group.h"
#include <arpa/inet.h>
#include <future>
#include <poll.h>
#include <string_view>
#include <thread>
#include <unistd.h>

using namespace bronx;
using namespace bronx::gateway;

namespace {

struct Fd {
    explicit Fd(int n) : n(n) {}
    ~Fd() { if(n >= 0) ::close(n); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int n;
};

sockaddr_in address(uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return addr;
}

bool write_all(int fd, std::string_view bytes) {
    while(!bytes.empty()) {
        auto n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if(n <= 0) return false;
        bytes.remove_prefix(n);
    }
    return true;
}

std::string read_until(int fd, std::string_view stop, int ms = 1200) {
    std::string out;
    auto due = upMs() + ms;
    while(leftMs(due)) {
        pollfd pfd{fd, POLLIN, 0};
        if(::poll(&pfd, 1, (int)leftMs(due)) <= 0) break;
        char buf[4096];
        auto n = ::recv(fd, buf, sizeof(buf), 0);
        if(n <= 0) break;
        out.append(buf, n);
        if(!stop.empty() && out.find(stop) != std::string::npos) break;
    }
    return out;
}

Fd request(uint16_t port, std::string_view path, bool http10 = false, int recvBuf = 0) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if(recvBuf) {
        TEST_CHECK(::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &recvBuf, sizeof(recvBuf)) == 0);
    }
    auto addr = address(port);
    TEST_CHECK(::connect(fd, (sockaddr*)&addr, sizeof(addr)) == 0);
    std::string head = "GET " + std::string(path) + (http10 ? " HTTP/1.0" : " HTTP/1.1");
    head += "\r\nHost: localhost\r\nLast-Event-ID: 41\r\nConnection: close\r\n\r\n";
    TEST_CHECK(write_all(fd, head));
    return Fd(fd);
}

uint16_t start(const GatewayServer::ptr& server) {
    TEST_CHECK(server->bind(BxAddress::LookupAny("127.0.0.1:0")));
    auto socks = server->getSocks();
    if(socks.empty()) return 0;
    auto addr = std::dynamic_pointer_cast<BxIpv4Address>(socks[0]->getLocalAddress());
    TEST_CHECK(server->start());
    return addr->getPort();
}

bool wait_released(const Endpoint::ptr& ep) {
    auto due = upMs() + 1000;
    while(ep->activeConns.load() && leftMs(due)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return ep->activeConns.load() == 0;
}

void test_encode() {
    SseEvent evt;
    evt.data = "one\r\ntwo\r三\n";
    evt.id = "";
    evt.event = "token";
    evt.retryMs = 0;
    std::string out;
    TEST_CHECK(SseWriter::encode(evt, 128, out));
    TEST_CHECK_EQ(out, "event: token\nid: \nretry: 0\ndata: one\ndata: two\ndata: 三\ndata: \n\n");
    auto saved = out;
    TEST_CHECK(!SseWriter::encode(evt, 4, out));
    TEST_CHECK_EQ(out, saved);
    evt.id = std::string(1, '\0');
    TEST_CHECK(!SseWriter::encode(evt, 128, out));
    evt.id.reset();
    evt.event.reset();
    evt.data = "\xf4\x90\x80\x80";
    TEST_CHECK(!SseWriter::encode(evt, 128, out));
    evt.data = "";
    evt.retryMs.reset();
    TEST_CHECK(SseWriter::encode(evt, 128, out));
    TEST_CHECK_EQ(out, "data: \n\n");
    SseQueue queue(10, 12);
    TEST_CHECK(queue.push(evt) == SsePush::OK);
    TEST_CHECK(queue.push(evt) == SsePush::FULL);
    queue.finish();
    TEST_CHECK(queue.push(evt) == SsePush::CLOSED);
    TEST_CHECK(isSse(" Text/Event-Stream \t; charset=utf-8"));
    TEST_CHECK(!isSse("text/event-streaming"));
}

} // namespace

int main() {
    set_hook_enable(false);
    test_encode();
    BxIoManager iom(3, "gw_sse");
    {
        auto done = std::make_shared<std::promise<SsePush>>();
        auto future = done->get_future();
        iom.post([done]() {
            SseQueue queue(10, 12);
            SseEvent evt;
            evt.data = "";
            TEST_CHECK(queue.push(evt) == SsePush::OK);
            done->set_value(queue.push(evt, 40));
        });
        bool ready = future.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
        TEST_CHECK(ready && future.get() == SsePush::FULL);
    }
    auto gw = std::make_shared<GatewayServer>(GatewayOptions{}, &iom, &iom);
    auto local = std::make_shared<SseQueue>();
    auto slow = std::make_shared<SseQueue>();
    auto group = std::make_shared<UpstreamGroup>("events", MakeLoadBalancer("round_robin"));
    group->setTimeouts(300, 1000, 5000);
    auto reg = std::make_shared<UpstreamRegistry>();
    reg->add(group);

    Fd listener(::socket(AF_INET, SOCK_STREAM, 0));
    auto addr = address(0);
    socklen_t len = sizeof(addr);
    if(::bind(listener.n, (sockaddr*)&addr, len) || ::listen(listener.n, 8)
       || ::getsockname(listener.n, (sockaddr*)&addr, &len)) {
        TEST_FAIL("upstream listener");
        return TEST_SUMMARY();
    }
    auto ep = std::make_shared<Endpoint>("127.0.0.1", ntohs(addr.sin_port), 1,
                                         CircuitBreakerConfig{}, ConnPoolConfig{});
    group->addEndpoint(ep);

    auto router = std::make_shared<Router>();
    RouteRule rule;
    rule.name = "events";
    rule.pathPattern = "/";
    rule.upstream = "events";
    rule.sse.noBuffer = true;
    router->addRoute(rule);
    rule.name = "idle";
    rule.pathPattern = "/idle";
    rule.sse.readIdleMs = 70;
    router->addRoute(rule);
    rule.name = "limit";
    rule.pathPattern = "/limit";
    rule.sse.readIdleMs = 0;
    rule.sse.maxMs = 90;
    router->addRoute(rule);

    auto chain = std::make_shared<MwChain>();
    chain->use(MakeRouterMiddleware(router, reg));
    chain->use(MakeProxyMiddleware(1000, 5000));
    gw->setRequestHandler([&](GatewayConnection& conn) {
        ReqCtx ctx(&conn);
        if(ctx.request()->getPath() == "/local") {
            TEST_CHECK(sendSse(ctx, local, 30));
        } else if(ctx.request()->getPath() == "/write") {
            TEST_CHECK(conn.socket()->setOption(SOL_SOCKET, SO_SNDBUF, 4096));
            SsePolicy policy;
            policy.writeMs = 70;
            TEST_CHECK(!sendSse(ctx, slow, 0, policy));
        } else {
            chain->run(ctx);
        }
    });
    uint16_t port = start(gw);
    auto before = GatewayMetrics::instance().snapshot();

    {
        auto cli = request(port, "/local");
        auto first = read_until(cli.n, ": heartbeat\n\n");
        TEST_CHECK_MSG(first.find(": heartbeat\n\n") != first.npos, first);
        TEST_CHECK_MSG(first.find("Cache-Control: no-cache, no-transform") != first.npos, first);
        SseEvent evt;
        evt.data = "local";
        TEST_CHECK(local->push(evt) == SsePush::OK);
        local->finish();
        auto last = read_until(cli.n, "");
        TEST_CHECK_MSG(last.find("data: local\n\n\r\n0\r\n\r\n") != last.npos, last);
    }
    {
        SseEvent evt;
        evt.data = std::string(60 * 1024, 'x');
        for(int i = 0; i < 4; ++i) TEST_CHECK(slow->push(evt) == SsePush::OK);
        auto cli = request(port, "/write", false, 4096);
        auto due = upMs() + 1000;
        auto endCount = []() {
            return GatewayMetrics::instance().snapshot().sseEnded[(size_t)SseEnd::WRITE_TIMEOUT];
        };
        while(endCount() == before.sseEnded[(size_t)SseEnd::WRITE_TIMEOUT] && leftMs(due)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        TEST_CHECK_EQ(endCount() - before.sseEnded[(size_t)SseEnd::WRITE_TIMEOUT], 1u);
        TEST_CHECK(slow->push(evt) == SsePush::CLOSED);
    }

    auto upstream = [&]() {
        pollfd pfd{listener.n, POLLIN, 0};
        if(::poll(&pfd, 1, 1200) <= 0) return Fd(-1);
        int fd = ::accept(listener.n, nullptr, nullptr);
        auto req = read_until(fd, "\r\n\r\n");
        TEST_CHECK_MSG(req.find("Last-Event-ID: 41") != req.npos, req);
        return Fd(fd);
    };
    constexpr std::string_view headers =
        "HTTP/1.1 200 OK\r\nContent-Type: Text/Event-Stream; charset=utf-8\r\n"
        "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";

    {
        auto cli = request(port, "/events", true);
        auto up = upstream();
        TEST_CHECK(::shutdown(cli.n, SHUT_WR) == 0);
        TEST_CHECK(write_all(up.n, headers));
        TEST_CHECK(write_all(up.n, "b\r\ndata: one\n\n"));
        auto first = read_until(cli.n, "data: one\n\n");
        TEST_CHECK_MSG(first.find("data: one\n\n") != first.npos, first);
        TEST_CHECK_MSG(first.find("HTTP/1.0 200") != first.npos, first);
        TEST_CHECK(first.find("Transfer-Encoding") == first.npos);
        TEST_CHECK(first.find("X-Accel-Buffering: no") != first.npos);
        std::this_thread::sleep_for(std::chrono::milliseconds(320));
        TEST_CHECK(write_all(up.n, "\r\nb\r\ndata: two\n\n\r\n0\r\n\r\n"));
        auto last = read_until(cli.n, "");
        TEST_CHECK_EQ(last, "data: two\n\n");
        TEST_CHECK(wait_released(ep));
    }

    for(auto path : {"/reset", "/idle", "/limit", "/stop"}) {
        auto cli = request(port, path);
        auto up = upstream();
        TEST_CHECK(write_all(up.n, headers));
        TEST_CHECK(write_all(up.n, "b\r\ndata: one\n\n\r\n"));
        auto first = read_until(cli.n, "data: one\n\n");
        TEST_CHECK_MSG(first.find("data: one\n\n") != first.npos, first);
        if(std::string_view(path) == "/reset") {
            linger rst{1, 0};
            TEST_CHECK(::setsockopt(cli.n, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst)) == 0);
            ::close(cli.n);
            cli.n = -1;
        }
        if(std::string_view(path) == "/stop") gw->stop();
        TEST_CHECK_MSG(wait_released(ep), path);
        if(cli.n >= 0) {
            auto last = read_until(cli.n, "");
            TEST_CHECK_MSG(last.find("0\r\n\r\n") == last.npos, last);
        }
    }

    gw->stop();
    TEST_CHECK(gw->waitDrain(1000));
    iom.stop();
    auto after = GatewayMetrics::instance().snapshot();
    TEST_CHECK_EQ(after.sseOpened - before.sseOpened, 7u);
    TEST_CHECK_EQ(after.sseActive, before.sseActive);
    TEST_CHECK_EQ(ep->stat.requests(UpMark::OK, UpWhy::NONE), 5u);
    for(auto reason : {SseEnd::DOWNSTREAM, SseEnd::READ_TIMEOUT, SseEnd::LIFETIME, SseEnd::STOP}) {
        TEST_CHECK_MSG(after.sseEnded[(size_t)reason] - before.sseEnded[(size_t)reason] == 1u,
                       sseEndName(reason));
    }
    return TEST_SUMMARY();
}
