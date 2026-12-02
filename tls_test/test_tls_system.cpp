#include "tls_loopback.h"
#include "memory_transport.h"
#include "reference_peer.h"
#include "test_controller.h"

#include <array>
#include <cstdio>
#include <source_location>
#include <thread>

using namespace bronx;
using namespace bronx_test;

namespace{

struct Handshake{
    bool ok;
    TlsInfo info;
    TlsError error;
};

Handshake connect_tls(const BxTlsConfig::ptr& server, const BxTlsConfig::ptr& client,
                      const TlsPeer& peer = test_peer()){
    BronxLoopback listener;
    BxIoManager iom(2, "tls-system");
    auto serve = tls_task(iom, [&]{
        auto tls = stream(listener.accept(), server);
        const bool ok = tls->handshake(tls_due());
        if(ok){
            check(tls->writeExact("x", 1) == 1, "server write after handshake");
            tls_shutdown(*tls);
        }
        return Handshake{ok, tls->info(), tls->error()};
    });
    auto request = tls_task(iom, [&]{
        auto tls = stream(listener.connect(), client, peer);
        const bool ok = tls->handshake(tls_due());
        if(ok){
            char byte = 0;
            check(tls->readExact(&byte, 1) == 1 && byte == 'x', "client read after handshake");
            tls_shutdown(*tls);
        }
        return Handshake{ok, tls->info(), tls->error()};
    });
    auto result = request.get();
    auto other = serve.get();
    if(result.ok){
        check_tls(other.ok, other.error, "server handshake");
        check(other.info.sessionReused == result.info.sessionReused, "session reuse differs between peers");
    }
    return result;
}

void full(const Handshake& result, bool offered){
    check_tls(result.ok, result.error, "full handshake");
    check(result.info.http11 && !result.info.sessionReused && result.info.sessionOffered == offered,
          "unexpected full-handshake session status");
}

void reused(const Handshake& result, std::source_location where = std::source_location::current()){
    check_tls(result.ok, result.error, "resume handshake");
    if(!result.info.http11 || !result.info.sessionOffered || !result.info.sessionReused){
        throw std::runtime_error(std::string(where.function_name()) + ":" + std::to_string(where.line())
            + (result.info.sessionOffered ? " offered session not reused" : " cache did not offer session"));
    }
}

void sessions(int version, bool allowTickets){
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto serverCfg = pem.server(version);
    if(!allowTickets) serverCfg.tickets = 0;
    auto clientCfg = pem.client(version);
    clientCfg.sessions = 1;
    clientCfg.sessionsPerPeer = 1;
    auto server = server_config(serverCfg);
    auto client = client_config(clientCfg);
    full(connect_tls(server, client), false);
    reused(connect_tls(server, client));
    if(allowTickets){
        auto rotateClient = client_config(clientCfg);
        full(connect_tls(server, rotateClient), false);
        TlsError error;
        check_tls(server->rotateTickets(error), error, "rotate tickets");
        reused(connect_tls(server, rotateClient));
        auto staleClient = client_config(clientCfg);
        full(connect_tls(server, staleClient), false);
        check_tls(server->rotateTickets(error), error, "rotate tickets");
        check_tls(server->rotateTickets(error), error, "expire oldest ticket key");
        full(connect_tls(server, staleClient), true);
    }
    const auto peer = test_peer();
    auto second = peer;
    second.endpoint = "other";
    full(connect_tls(server, client, second), false);
    full(connect_tls(server, client, peer), false);
    auto newServer = server_config(serverCfg);
    full(connect_tls(newServer, client, peer), true);
    reused(connect_tls(newServer, client, peer));
    client->retire();
    full(connect_tls(newServer, client, peer), false);
    full(connect_tls(newServer, client, peer), false);

    clientCfg.sessionBytes = 1;
    auto small = client_config(clientCfg);
    full(connect_tls(server, small), false);
    full(connect_tls(server, small), false);
}

void identity(){
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto client = client_config(pem.client(TLS1_3_VERSION));
    auto cfg = pem.server(TLS1_3_VERSION);
    TlsFixture wildcardFixture(TLS1_3_VERSION);
    TestPem wildcardPem(wildcardFixture);
    auto wildcard = wildcardPem.server(TLS1_3_VERSION).fallback;
    wildcard.names = {"*.example.test"};
    cfg.sites[0].names = {TlsFixture::host};
    cfg.sites.push_back(std::move(wildcard));
    auto server = server_config(cfg);
    full(connect_tls(server, client), false);
    auto peer = test_peer();
    peer.sni = "A.Example.Test.";
    full(connect_tls(server, client_config(wildcardPem.client(TLS1_3_VERSION)), peer), false);
    check(!connect_tls(server, client, peer).ok, "SNI used the wrong certificate");
    peer.sni = "a.b.example.test";
    check(!connect_tls(server, client, peer).ok, "multi-label wildcard matched");
    peer.sni = "unknown.test";
    check(!connect_tls(server, client, peer).ok, "unknown SNI matched");
    peer.sni = TlsFixture::host;
    peer.name = "wrong.test";
    auto wrong = connect_tls(server, client, peer);
    check(!wrong.ok && wrong.error.verify == X509_V_ERR_HOSTNAME_MISMATCH, "wrong DNS verified");
    peer.name = "127.0.0.2";
    wrong = connect_tls(server, client, peer);
    check(!wrong.ok && wrong.error.verify == X509_V_ERR_IP_ADDRESS_MISMATCH, "wrong IP verified");
    peer.name = "127.0.0.1";
    peer.sni.clear();
    full(connect_tls(server, client, peer), false);

    wrong = connect_tls(server_config(wildcardPem.server(TLS1_3_VERSION)), client);
    check(!wrong.ok && wrong.error.why == TlsWhy::Verify, "unknown CA verified");
    using Cert = TlsFixture::Cert;
    for(auto [kind, expected] : std::array{
        std::pair{Cert::Expired, X509_V_ERR_CERT_HAS_EXPIRED},
        std::pair{Cert::Future, X509_V_ERR_CERT_NOT_YET_VALID},
        std::pair{Cert::CommonNameOnly, X509_V_ERR_HOSTNAME_MISMATCH},
        std::pair{Cert::ClientOnly, X509_V_ERR_INVALID_PURPOSE}
    }){
        TlsFixture bad(TLS1_3_VERSION, kind);
        TestPem badPem(bad);
        auto result = connect_tls(server_config(badPem.server(TLS1_3_VERSION)),
                                  client_config(badPem.client(TLS1_3_VERSION)));
        check_tls(!result.ok && result.error.why == TlsWhy::Verify
                      && result.error.verify == expected, result.error, "wrong verification result");
    }

    cfg.sites[0].names.push_back("TLS.test.");
    TlsError error;
    check(!BxTlsConfig::Server(cfg, error), "duplicate normalized SNI accepted");
    cfg.sites[0].names.pop_back();
    cfg.sites[0].key = wildcardPem.server(TLS1_3_VERSION).fallback.key;
    check(!BxTlsConfig::Server(cfg, error), "mismatched private key accepted");
}

void independent_client(int version, bool tickets){
    constexpr size_t cap = 17 * 1024;
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto cfg = pem.server(version);
    if(!tickets) cfg.tickets = 0;
    cfg.sites[0].names = {TlsFixture::host};
    auto other = cfg.fallback;
    other.names = {"*.example.test"};
    cfg.sites.push_back(std::move(other));
    auto server = server_config(cfg);
    std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> saved(nullptr, SSL_SESSION_free);

    enum class Alpn { Http11, Http2, Absent };
    auto connect = [&](const BxTlsConfig::ptr& profile, const char* sni,
                       bool reused, bool success, Alpn protocol = Alpn::Http11){
        auto tls = engine(profile, {}, cap);
        ReferencePeer ref(fixture.client(), cap, TlsFixture::host);
        check(SSL_set_tlsext_host_name(ref.ssl(), sni) == 1, "reference SNI");
        const unsigned char alpn[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
        const unsigned char h2Only[] = {2, 'h', '2'};
        if(protocol != Alpn::Absent){
            const bool h2 = protocol == Alpn::Http2;
            check(SSL_set_alpn_protos(ref.ssl(), h2 ? h2Only : alpn, h2 ? sizeof(h2Only) : sizeof(alpn)) == 0,
                  "reference ALPN");
        }
        if(saved) check(SSL_set_session(ref.ssl(), saved.get()) == 1, "reference offer session");
        MemoryTransport c2s(cap, cap), s2c(cap, cap);
        bool serverReady = false;
        bool clientReady = false;
        bool failed = false;
        drive_tls("independent TLS handshake", [&]{
            if(!clientReady){
                auto step = ref.handshake();
                check(step.done() || step.wantsIo(), "reference ALPN/session handshake");
                clientReady = step.done();
            }
            bool progress = c2s.pump(ref, *tls);
            if(!serverReady){
                auto step = tls->handshake();
                failed = step.failed;
                if(failed) return TlsRound{true, true};
                serverReady = step.done;
            }
            progress |= s2c.pump(*tls, ref);
            return TlsRound{progress, serverReady && clientReady};
        });
        check(failed != success, "unexpected independent TLS handshake result");
        if(!success){
            check(tls->error().why == TlsWhy::Protocol, "ALPN rejection misclassified");
            return;
        }
        check(tls->info().http11 == (protocol == Alpn::Http11), "unexpected ALPN selection");
        check(tls->info().sessionReused == reused && bool(SSL_session_reused(ref.ssl())) == reused,
              "server accepted a session outside its identity or generation");
        char byte;
        auto received = ref.read(&byte, 1);
        check(received.wantsIo(), "reference session ticket read");
        if(!saved){
            saved.reset(SSL_SESSION_dup(SSL_get_session(ref.ssl())));
            check(saved && SSL_SESSION_is_resumable(saved.get()), "reference session missing");
        }
        bool a = false, b = false;
        drive_tls("independent TLS shutdown", [&]{
            if(!a) a = tls->shutdown().done;
            if(!b) b = ref.shutdown().done();
            bool progress = s2c.pump(*tls, ref);
            progress |= c2s.pump(ref, *tls);
            return TlsRound{progress, a && b};
        });
    };
    connect(server, TlsFixture::host, false, true);
    connect(server, TlsFixture::host, true, true);
    connect(server, "other.example.test", false, true);
    connect(server_config(cfg), TlsFixture::host, false, true);
    connect(server, TlsFixture::host, false, false, Alpn::Http2);
    saved.reset();
    connect(server, TlsFixture::host, false, false, Alpn::Absent);
    cfg.policy.allowNoAlpn = true;
    auto fallback = server_config(cfg);
    connect(fallback, TlsFixture::host, false, true, Alpn::Absent);
    connect(fallback, TlsFixture::host, false, false, Alpn::Http2);

    if(!tickets){
        cfg.sessionIds = 1;
        auto small = server_config(cfg);
        saved.reset();
        connect(small, TlsFixture::host, false, true);
        auto oldest = std::move(saved);
        connect(small, TlsFixture::host, false, true);
        connect(small, TlsFixture::host, true, true);
        saved = std::move(oldest);
        connect(small, TlsFixture::host, false, true);
    }
}

void session_expiry(){
    using namespace std::chrono_literals;
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto cfg = pem.client(TLS1_3_VERSION);
    cfg.policy.sessionTimeout = 2s;
    auto client = client_config(cfg);
    auto server = server_config(pem.server(TLS1_3_VERSION));
    full(connect_tls(server, client), false);
    // Consume one of the two TLS 1.3 tickets to prove the cache was populated.
    check(engine(client, test_peer(), 256)->info().sessionOffered, "cache empty before TTL");
    std::this_thread::sleep_for(2100ms);
    check(!engine(client, test_peer(), 256)->info().sessionOffered, "ticket survived TTL");
    full(connect_tls(server, client), false);
}

void client_ticket_limit(){
    constexpr int version = TLS1_3_VERSION;
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto server = server_config(pem.server(version));
    auto cfg = pem.client(version);
    cfg.sessions = 8;
    for(size_t limit : {0u, 1u, 2u}){
        cfg.sessionsPerPeer = limit;
        auto client = client_config(cfg);
        auto peer = test_peer();
        full(connect_tls(server, client, peer), false);
        auto otherPort = peer;
        ++otherPort.port;
        auto otherSni = peer;
        otherSni.sni = "a.example.test";
        auto otherName = peer;
        otherName.name = "127.0.0.1";
        otherName.sni = TlsFixture::host;
        for(const auto& different : {otherPort, otherSni, otherName}){
            check(!engine(client, different, 256)->info().sessionOffered,
                  "client cache crossed a peer identity boundary");
        }
        for(size_t i = 0; i < limit; ++i){
            check(engine(client, peer, 256)->info().sessionOffered, "missing TLS 1.3 ticket");
        }
        check(!engine(client, peer, 256)->info().sessionOffered, "ticket reused or per-peer limit exceeded");
    }
}

void preloaded_profiles(){
    BxTlsConfig::ptr server;
    BxTlsConfig::ptr client;
    {
        TlsFixture fixture(TLS1_3_VERSION);
        TestPem pem(fixture);
        server = server_config(pem.server(TLS1_3_VERSION));
        client = client_config(pem.client(TLS1_3_VERSION));
    }
    full(connect_tls(server, client), false);
}

}

int main(){
    try{
        identity();
        preloaded_profiles();
        std::puts("PASS TLS certificate identity, validity, purpose, SNI and preloaded profiles");
        sessions(TLS1_2_VERSION, false);
        sessions(TLS1_2_VERSION, true);
        sessions(TLS1_3_VERSION, true);
        independent_client(TLS1_2_VERSION, false);
        independent_client(TLS1_2_VERSION, true);
        independent_client(TLS1_3_VERSION, true);
        session_expiry();
        client_ticket_limit();
        std::puts("PASS TLS session IDs, tickets, cache limits, rotation and generation isolation");
        return 0;
    } catch(const std::exception& error){
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}
