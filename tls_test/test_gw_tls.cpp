#include "tls_loopback.h"
#include "conf.h"
#include "conn.h"
#include "fiber_sync.h"
#include "io.h"
#include "middlewares/stubs.h"
#include "sock_stream.h"
#include "tls_tunnel.h"
#include "upstream.h"
#include <fstream>
#include <yaml-cpp/yaml.h>

using namespace bronx;
using namespace bronx::gateway;
using namespace bronx_test;
using namespace std::chrono_literals;

namespace {

struct Gateway : GatewayServer {
    using GatewayServer::GatewayServer;
    using GatewayServer::onConnection;
};

struct Peer {
    BxSocket::ptr sock;
    Stream::ptr io;
    BxTlsStream::ptr tls;

    Peer(BxSocket::ptr socket, const BxTlsConfig::ptr& cfg = {}, const TlsPeer& who = {})
        : sock(std::move(socket)) {
        sock->setRecvTimeout(2000);
        sock->setSendTimeout(2000);
        if(cfg){
            tls = stream(sock, cfg, who);
            tls_handshake(*tls);
            io = tls;
        } else io = std::make_shared<BxSocketStream>(sock);
    }

    void send(std::string_view data) {
        check(io->writeExact(data.data(), data.size()) == int(data.size()), "peer write");
    }

    std::string read(size_t len) {
        std::string data(len, '\0');
        check(io->readExact(data.data(), len) == int(len), "peer read");
        return data;
    }

    std::string head() {
        std::string data;
        while(data.size() < 8192 && !data.ends_with("\r\n\r\n")) data += read(1);
        check(data.ends_with("\r\n\r\n"), "missing HTTP head");
        return data;
    }

    void end() {
        if(tls) tls_shutdown(*tls);
        else check(::shutdown(sock->getSocket(), SHUT_WR) == 0, "plain half close");
    }

    void eof() {
        char byte = 0;
        check(io->read(&byte, 1) == 0, "peer expected clean EOF");
    }
};

YAML::Node config(const TestPem& pem, bool listener = true) {
    auto cfg = YAML::Load("tls: {handshake_ms: 700, inbound_limit: 1, outbound_limit: 1}");
    auto cert = pem.server(TLS1_3_VERSION).fallback;
    auto site = cfg["tls"]["servers"]["front"];
    site["default"]["chain"] = cert.chain;
    site["default"]["key"] = cert.key;
    site["sites"][0]["names"].push_back(TlsFixture::host);
    site["sites"][0]["chain"] = cert.chain;
    site["sites"][0]["key"] = cert.key;
    cfg["tls"]["clients"]["backend"]["ca"] = pem.client(TLS1_3_VERSION).ca;
    if(listener) cfg["server"]["tls_profile"] = "front";
    return cfg;
}

std::string save(const TestPem& pem, const YAML::Node& yaml) {
    auto path = std::filesystem::path(pem.client(TLS1_3_VERSION).ca).parent_path() / "gateway.yml";
    std::ofstream file(path);
    file << yaml << '\n';
    check(bool(file), "write test gateway config");
    return path.string();
}

void inbound_reload() {
    TlsFixture a(TLS1_3_VERSION), b(TLS1_3_VERSION);
    TestPem first(a), second(b);
    BxIoManager iom(3, "gw-tls-in");
    std::mutex mutex;
    FiberCondition run;
    std::atomic<bool> entered{false};
    bool finish = false;
    auto gw = std::make_shared<Gateway>(GatewayOptions{}, &iom, &iom);
    struct Stop {
        Gateway& gw;
        ~Stop() { gw.stop(); gw.waitDrain(1500); }
    } stop{*gw};
    auto path = save(first, config(first));
    check(gw->reload(path), "load initial listener");
    gw->setRequestHandler([&](GatewayConnection& conn) {
        check(bool(conn.tls()), "request arrived before TLS");
        if(conn.request()->getPath() == "/drain") {
            std::unique_lock lock(mutex);
            entered = true;
            run.wait(lock, [&] { return finish; });
        }
        std::string body;
        int n;
        while((n = conn.requestBody()->readChunk(body)) > 0) {}
        check(n == 0, "read HTTPS body");
        auto rsp = std::make_shared<GwResponse>();
        rsp->setStatus(200);
        check(conn.sendResponse(rsp, body.empty() ? "ok" : body) > 0, "reply over TLS");
    });
    check(gw->bind(BxIpv4Address::Create("127.0.0.1", 0)) && gw->start(), "start gateway fixture");
    auto address = gw->getSocks().front()->getLocalAddress();
    auto connect = [&] {
        auto sock = BxSocket::MakeTcp(address);
        check(sock->connect(address, 1000), "connect gateway fixture");
        return sock;
    };
    auto oldClient = client_config(first.client(TLS1_3_VERSION));
    auto newClient = client_config(second.client(TLS1_3_VERSION));
    auto open = [&](const auto& cfg) {
        return tls_task(iom, [&, cfg] { return Peer(connect(), cfg, test_peer()); }).get();
    };
    auto request = [&](Peer& peer, std::string_view wire, std::string_view response) {
        tls_task(iom, [&] {
            peer.send(wire);
            check(peer.head().starts_with("HTTP/1.1 200"), "HTTPS response status");
            check(peer.read(response.size()) == response, "HTTPS response body");
        }).get();
    };

    auto old = open(oldClient);
    request(old, "POST / HTTP/1.1\r\nHost: tls.test\r\nContent-Length: 3\r\n\r\nabc", "abc");
    auto changed = config(second);
    changed["tls"]["servers"]["front"]["default"]["key"] = "/missing-test-key";
    auto before = gw->getConfig();
    check(!gw->reload(save(second, changed)) && gw->getConfig() == before, "bad key changed generation");
    check(!gw->reload(save(second, config(second, false))) && gw->getConfig() == before,
          "listener mode hot-switched");
    check(gw->reload(save(second, config(second))) && gw->getConfig() != before, "publish new generation");

    auto fresh = open(newClient);
    request(fresh, "GET / HTTP/1.1\r\nHost: tls.test\r\n\r\n", "ok");
    request(old, "GET / HTTP/1.1\r\nHost: tls.test\r\n\r\n", "ok");
    tls_task(iom, [&] {
        auto tls = stream(connect(), oldClient, test_peer());
        check(!tls->handshake(tls_due()) && tls->error().why == TlsWhy::Verify, "new listener used old certificate");
    }).get();

    auto waitHandshake = [&](const char* count) {
        auto expected = std::string("gateway_tls_handshaking{direction=\"in\"} ") + count + "\n";
        auto due = std::chrono::steady_clock::now() + 500ms;
        while(gw->tlsMetrics().find(expected) == std::string::npos) {
            check(std::chrono::steady_clock::now() < due, "unexpected inbound handshake count");
            std::this_thread::sleep_for(1ms);
        }
    };
    waitHandshake("0");
    auto silent = tls_task(iom, connect).get();
    waitHandshake("1");
    tls_task(iom, [&] {
        auto tls = stream(connect(), newClient, test_peer());
        check(!tls->handshake(tls_due()), "inbound quota admitted a second handshake");
    }).get();
    check(gw->tlsMetrics().find("gateway_tls_handshake_rejected_total{direction=\"in\"} 1") != std::string::npos,
          "inbound quota rejection metric missing");
    silent->close();
    waitHandshake("0");
    auto recovered = open(newClient);
    request(recovered, "GET / HTTP/1.1\r\nHost: tls.test\r\n\r\n", "ok");

    auto inFlight = tls_task(iom, [&] {
        recovered.send("GET /drain HTTP/1.1\r\nHost: tls.test\r\n\r\n");
        check(recovered.head().starts_with("HTTP/1.1 200") && recovered.read(2) == "ok",
              "drain interrupted active HTTPS response");
        recovered.eof();
        recovered.end();
    });
    auto due = tls_due();
    while(!entered && std::chrono::steady_clock::now() < due) std::this_thread::sleep_for(1ms);
    gw->drain(250);
    {
        std::lock_guard lock(mutex);
        finish = true;
        run.notify_all();
    }
    check(entered, "drain test did not reach active handler");
    inFlight.get();
    check(gw->waitDrain(1500), "drain did not reclaim idle HTTPS connections");
}

void upstream_pool() {
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto cfg = pem.server(TLS1_3_VERSION);
    auto server = server_config(cfg);
    auto state = std::make_shared<TlsState>();
    BronxLoopback listener;
    BxIoManager iom(3, "gw-tls-out");
    TlsEndpoint tls{client_config(pem.client(TLS1_3_VERSION)), test_peer(), 1, 500ms};
    auto pool = std::make_shared<ConnectionPool>(listener.local(), ConnPoolConfig{}, tls, state);
    auto a = tls_task(iom, [&] { return Peer(listener.accept(), server); });
    auto conn = tls_task(iom, [&] {
        AcqWhy why;
        auto conn = pool->connect(1000, upMs() + 2000, why);
        check(bool(conn.tls) && why == AcqWhy::NONE, "outbound handshake");
        return conn;
    }).get();
    auto peer = a.get();
    auto socket = conn.sock;
    tls_task(iom, [&] {
        pool->put(std::move(conn), true);
        check(pool->idleCount() == 1, "post-handshake tickets prevented reuse");
        bool reused;
        AcqWhy why;
        conn = pool->borrow(1000, upMs() + 2000, reused, why);
        check(reused && conn.sock == socket && conn.tls, "pool did not return TLS stream");
        pool->put(std::move(conn), true);
    }).get();
    tls_task(iom, [&] { peer.send("unexpected plaintext"); }).get();
    auto fresh = tls_task(iom, [&] { return Peer(listener.accept(), server); });
    tls_task(iom, [&] {
        bool reused = false;
        AcqWhy why;
        conn = pool->borrow(1000, upMs() + 2000, reused, why);
        check(conn.tls && !reused && conn.sock != socket && !socket->isConnected(),
              "pool reused unexpected TLS application data");
        pool->retire();
        pool->put(std::move(conn), true);
        check(pool->idleCount() == 0, "retired TLS connection was pooled");
    }).get();
    auto freshPeer = fresh.get();

    CircuitBreakerConfig cb;
    HealthCheckConfig health;
    health.enabled = true;
    health.unhealthyThreshold = 1;
    auto group = std::make_shared<UpstreamGroup>("test", MakeLoadBalancer("round_robin"));
    group->setHealthCheck(health);
    auto ep = std::make_shared<Endpoint>("127.0.0.1", listener.local()->getPort(), 1, cb, ConnPoolConfig{}, 1,
                                         tls, state, listener.local());
    group->addEndpoint(ep);
    auto serve = tls_task(iom, [&] {
        Peer peer(listener.accept(), server);
        check(peer.head().starts_with("GET /healthz "), "bad health request");
        peer.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    });
    tls_task(iom, [&] { group->runHealthCheckOnce(); }).get();
    serve.get();
    check(ep->healthy && ep->lastHealthStatus == 200, "HTTPS health check failed");

    tls.peer.name = "bad.test";
    tls.peer.sni = TlsFixture::host;
    ep->pool = std::make_shared<ConnectionPool>(listener.local(), ConnPoolConfig{}, tls, state);
    auto peerFail = tls_task(iom, [&] {
        auto stream = bronx_test::stream(listener.accept(), server);
        check(!stream->handshake(tls_due()), "invalid HTTPS identity passed health check");
    });
    tls_task(iom, [&] { group->runHealthCheckOnce(); }).get();
    peerFail.get();
    check(!ep->healthy && ep->healthCheckFails == 1, "bad certificate did not mark unhealthy");
}

void upstream_limit() {
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto state = std::make_shared<TlsState>();
    auto client = client_config(pem.client(TLS1_3_VERSION));
    auto server = server_config(pem.server(TLS1_3_VERSION));
    BronxLoopback listener;
    BxIoManager iom(3, "gw-tls-limit");
    auto group = std::make_shared<UpstreamGroup>("limit", MakeLoadBalancer("round_robin"));
    auto ep = std::make_shared<Endpoint>("127.0.0.1", listener.local()->getPort(), 1,
        CircuitBreakerConfig{}, ConnPoolConfig{}, 0, TlsEndpoint{client, test_peer(), 1, 1s},
        state, listener.local());
    group->addEndpoint(ep);
    auto accepted = tls_task(iom, [&] { return listener.accept(); });
    auto pending = tls_task(iom, [&] { return group->tryAcquire(1000, upMs() + 2000); });
    auto silent = accepted.get();
    auto due = std::chrono::steady_clock::now() + 500ms;
    while(state->metrics().find("gateway_tls_handshaking{direction=\"out\"} 1") == std::string::npos
            && std::chrono::steady_clock::now() < due) std::this_thread::sleep_for(1ms);
    auto rejected = tls_task(iom, [&] { return group->tryAcquire(1000, upMs() + 2000); }).get();
    check(!rejected && rejected.why == AcqWhy::BUSY && ep->stat.rejects(UpWhy::BUSY) == 1,
          "outbound quota did not reject locally");
    check(ep->cb->state() == CircuitBreaker::State::CLOSED && ep->healthy,
          "local rejection changed endpoint health");
    auto rejectedPeer = tls_task(iom, [&] { return listener.accept(); }).get();
    silent->close();
    check(!pending.get() && ep->activeConns == 0, "failed handshake retained endpoint hold");
    auto peer = tls_task(iom, [&] { return Peer(listener.accept(), server); });
    tls_task(iom, [&] {
        auto conn = group->tryAcquire(1000, upMs() + 2000);
        check(bool(conn.tls), "outbound quota not recovered");
        group->release(conn, true);
    }).get();
    auto completedPeer = peer.get();
    check(ep->activeConns == 0, "successful lease was not released");
}

void https_proxy() {
    constexpr int version = TLS1_3_VERSION;
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto client = client_config(pem.client(version));
    auto server = server_config(pem.server(version));
    BronxLoopback frontend, backend;
    BxIoManager iom(4, "gw-tls-proxy");
    Gateway gw(GatewayOptions{}, &iom, &iom);
    auto yaml = config(pem);
    auto upstream = yaml["upstreams"][0];
    upstream["name"] = "app";
    auto endpoint = upstream["endpoints"][0];
    endpoint["host"] = "127.0.0.1";
    endpoint["port"] = backend.local()->getPort();
    endpoint["tls_profile"] = "backend";
    endpoint["tls_name"] = TlsFixture::host;
    auto cfg = GatewayConfig::BuildSnapshotFromYaml(yaml);
    auto group = cfg->upstreams->get("app");
    check(group && group->endpointCount() == 1, "configured HTTPS endpoint missing");
    gw.setConfig(std::move(cfg));
    std::atomic<bool> forwardOk{false};
    gw.setRequestHandler([&](GatewayConnection& conn) {
        ReqCtx ctx(&conn);
        ctx.route().matched = true;
        ctx.route().upstream = group;
        forwardOk = Upstream::forward(ctx, 1000, 1000) == ForwardResult::OK;
    });
    auto serve = tls_task(iom, [&] {
        Peer peer(backend.accept(), server);
        auto head = peer.head();
        check(head.starts_with("POST /demo HTTP/1.1") && head.find("X-Forwarded-Proto: https") != std::string::npos,
              "HTTPS proxy lost request head or scheme");
        check(peer.read(3) == "req", "HTTPS proxy lost request body");
        peer.send("HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\nrsp");
    });
    auto proxy = tls_task(iom, [&] { gw.onConnection(frontend.accept()); });
    auto request = tls_task(iom, [&] {
        Peer peer(frontend.connect(), client, test_peer());
        peer.send("POST /demo HTTP/1.1\r\nHost: tls.test\r\nContent-Length: 3\r\n"
                  "Expect: 100-continue\r\nConnection: close\r\n\r\n");
        check(peer.head().starts_with("HTTP/1.1 100"), "HTTPS proxy did not encrypt 100 Continue");
        peer.send("req");
        check(peer.head().starts_with("HTTP/1.1 200"), "HTTPS proxy response status");
        check(peer.read(3) == "rsp", "HTTPS proxy response body");
        peer.eof();
        peer.end();
    });
    request.get();
    serve.get();
    proxy.get();
    check(forwardOk && group->endpoints()[0]->pool->idleCount() == 0, "HTTPS proxy retained closed upstream");
}

void websocket(bool down, bool up, int version) {
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto client = client_config(pem.client(version));
    auto server = server_config(pem.server(version));
    BxIoManager iom(4, "gw-wss");
    Gateway gw(GatewayOptions{}, &iom, &iom);
    auto doc = config(pem, down);
    if(down){
        const std::string protocol = version == TLS1_2_VERSION ? "1.2" : "1.3";
        doc["tls"]["servers"]["front"]["min_version"] = protocol;
        doc["tls"]["servers"]["front"]["max_version"] = protocol;
    }
    gw.setConfig(GatewayConfig::BuildSnapshotFromYaml(doc));
    BronxLoopback frontend, backend;
    auto state = std::make_shared<TlsState>();
    auto group = std::make_shared<UpstreamGroup>("ws", MakeLoadBalancer("round_robin"));
    auto ep = std::make_shared<Endpoint>("127.0.0.1", backend.local()->getPort(), 1,
        CircuitBreakerConfig{}, ConnPoolConfig{}, 1,
        up ? TlsEndpoint{client, test_peer(), 1, 500ms} : TlsEndpoint{}, state, backend.local());
    group->addEndpoint(ep);
    auto ws = MakeWebSocketTunnelStub(1000, 1500);
    gw.setRequestHandler([&](GatewayConnection& conn) {
        ReqCtx ctx(&conn);
        ctx.route().matched = true;
        ctx.route().upstream = group;
        ws->handle(ctx, [] { check(false, "WS request skipped middleware"); });
        check(ctx.respState() == RespState::TUNNEL, "WS did not commit 101");
    });
    auto serve = tls_task(iom, [&] {
        Peer peer(backend.accept(), up ? server : nullptr);
        check(peer.head().starts_with("GET /ws "), "bad WS request");
        peer.send("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                  "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\nup");
        check(peer.read(4) == "down", "client pre-read lost");
        check(peer.read(4) == "ping", "client-to-upstream did not progress");
        peer.send("pong");
        if(peer.tls) peer.end();
        else { peer.end(); peer.eof(); }
    });
    auto proxy = tls_task(iom, [&] { gw.onConnection(frontend.accept()); });
    auto request = tls_task(iom, [&] {
        Peer peer(frontend.connect(), down ? client : nullptr, test_peer());
        peer.send("GET /ws HTTP/1.1\r\nHost: tls.test\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                  "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\ndown");
        check(peer.head().starts_with("HTTP/1.1 101"), "missing WS 101");
        check(peer.read(2) == "up", "upstream pre-read lost");
        peer.send("ping");
        check(peer.read(4) == "pong", "upstream-to-client did not progress");
        peer.eof();
        peer.end();
    });
    request.get();
    serve.get();
    proxy.get();
    check(ep->activeConns == 0 && ep->pool->idleCount() == 0 && iom.getPendingEventCount() == 0,
          "tunnel left a live lease or I/O registration");
}

void tunnel_backpressure() {
    constexpr int version = TLS1_3_VERSION;
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto client = client_config(pem.client(version));
    auto server = server_config(pem.server(version));
    BronxLoopback listener;
    BxIoManager iom(4, "tls-duplex");
    auto open = [&](BxSocket::ptr sock, const BxTlsConfig::ptr& cfg, const TlsPeer& peer) {
        check(sock->setOption(SOL_SOCKET, SO_RCVBUF, 4096)
                  && sock->setOption(SOL_SOCKET, SO_SNDBUF, 4096), "configure duplex socket buffers");
        Peer conn(sock, cfg, peer);
        auto driver = TlsTunnel::Start(sock, conn.tls);
        check(bool(driver), "start duplex driver");
        return driver;
    };
    auto accepted = tls_task(iom, [&] { return open(listener.accept(), server, {}); });
    auto connected = tls_task(iom, [&] { return open(listener.connect(), client, test_peer()); });
    auto left = connected.get();
    auto right = accepted.get();
    auto exercise = [&](const TlsTunnel::ptr& from, const TlsTunnel::ptr& to, char symbol) {
        constexpr size_t count = 64 * 1024;
        auto send = tls_task(iom, [=] {
            std::string data(16384, symbol);
            auto due = tls_due();
            for(size_t sent = 0; sent < count;) {
                int n = from->write(data.data(), data.size(), due);
                check(n > 0, "duplex write stalled");
                sent += n;
            }
            check(from->closeWrite(due), "duplex close_notify");
        });
        auto read = tls_task(iom, [=] {
            char buf[2048];
            auto due = tls_due();
            size_t read = 0;
            for(;;) {
                int n = to->read(buf, sizeof(buf), due);
                check(n >= 0, "duplex read stalled");
                if(!n) break;
                check(std::all_of(buf, buf + n, [=](char c) { return c == symbol; }), "duplex data differed");
                read += n;
            }
            check(read == count, "duplex close lost application bytes");
        });
        return std::pair(std::move(send), std::move(read));
    };
    auto a = exercise(left, right, 'a');
    auto b = exercise(right, left, 'b');
    a.first.get();
    a.second.get();
    b.first.get();
    b.second.get();
    tls_task(iom, [&] {
        left->join();
        right->join();
    }).get();
    check(iom.getPendingEventCount() == 0, "duplex driver leaked registrations");
}

}

int main() {
    try {
        inbound_reload();
        std::puts("PASS gateway inbound TLS, certificate reload, handshake limit and drain");
        upstream_pool();
        upstream_limit();
        std::puts("PASS gateway upstream TLS pool, retirement and health policy");
        https_proxy();
        std::puts("PASS HTTPS proxy streams, native scheme and 100 Continue");
        for(auto version : {TLS1_2_VERSION, TLS1_3_VERSION}){
            for(bool down : {false, true}) for(bool up : {false, true}) {
                websocket(down, up, version);
                std::printf("PASS WebSocket TLS=%x inbound=%d upstream=%d\n", version, down, up);
            }
        }
        tunnel_backpressure();
        std::puts("PASS simultaneous TLS tunnel read/write and bounded shutdown");
    } catch(const std::exception& e) {
        std::fprintf(stderr, "FAIL %s\n", e.what());
        return 1;
    }
}
