#include "memory_transport.h"
#include "reference_peer.h"
#include "test_controller.h"
#include "tls_test_util.h"

#include <array>
#include <cstdio>
#include <random>

using namespace bronx;
using namespace bronx_test;

namespace{

TlsStep convert(const PeerStep& step){
    return {
        .want = step.error == SSL_ERROR_WANT_WRITE ? TlsWant::Output
             : step.error == SSL_ERROR_WANT_READ ? TlsWant::Input : TlsWant::None,
        .bytes = step.bytes,
        .done = step.done(),
        .peerClosed = step.error == SSL_ERROR_ZERO_RETURN,
        .failed = step.error != SSL_ERROR_NONE && step.error != SSL_ERROR_ZERO_RETURN && !step.wantsIo()
    };
}

void cross_check(int version, bool bronxClient, bool& wantWrite, bool& wantReadWithOutput){
    constexpr size_t cap = 256;
    const size_t fragment = version == TLS1_2_VERSION ? 37 : 1;
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto client = pem.client(version);
    auto server = pem.server(version);
    client.policy.allowNoAlpn = true;
    server.policy.allowNoAlpn = true;
    auto tls = engine(bronxClient ? client_config(client) : server_config(server),
                      bronxClient ? test_peer() : TlsPeer{}, cap);
    ReferencePeer ref(bronxClient ? fixture.server() : fixture.client(), cap,
                      bronxClient ? nullptr : TlsFixture::host);
    MemoryTransport forward(cap, fragment);
    MemoryTransport back(cap, 37);
    auto pump = [&]{
        const bool a = forward.pump(*tls, ref);
        return back.pump(ref, *tls) || a;
    };

    bool ready = false;
    bool refReady = false;
    drive_tls("Bronx handshake", [&]{
        char byte = 0;
        if(!ready){
            ERR_raise(ERR_LIB_USER, 7);
            auto s = tls->handshake();
            check_tls(!s.failed, tls->error(), "Bronx handshake");
            check(ERR_peek_error() == 0, "TLS step left stale ERR");
            ready = s.done;
            wantWrite |= s.want == TlsWant::Output;
            wantReadWithOutput |= s.want == TlsWant::Input && s.output;
        } else if(!refReady){
            auto s = tls->read(&byte, 1);
            check_tls(!s.failed && !s.bytes, tls->error(), "Bronx post-handshake read");
        }
        if(!refReady){
            auto s = convert(ref.handshake());
            check(!s.failed, "reference handshake");
            refReady = s.done;
        } else if(!ready){
            auto s = convert(ref.read(&byte, 1));
            check(!s.failed && !s.bytes, "reference post-handshake read");
        }
        return TlsRound{pump(), ready && refReady};
    });
    check(tls->info().version == TestPem::tlsVersion(version), "wrong TLS version");
    std::mt19937 random(21);
    bool wantWriteDuringTransfer = false;
    auto transfer = [&](size_t len, bool fromBronx){
        std::vector<unsigned char> data(len);
        for(auto& byte : data) byte = static_cast<unsigned char>(random());
        std::vector<unsigned char> got(len);
        size_t sent = 0;
        size_t read = 0;
        drive_tls("Bronx application data", [&]{
            bool progress = false;
            if(sent < len){
                auto* buf = data.data() + sent;
                auto s = fromBronx ? tls->write(buf, len - sent) : convert(ref.write(buf, len - sent));
                check_tls(!s.failed, tls->error(), "write application data");
                wantWriteDuringTransfer |= fromBronx && s.want == TlsWant::Output;
                sent += s.bytes;
                progress = s.bytes != 0;
            }
            progress |= pump();
            if(read < len){
                auto* buf = got.data() + read;
                auto s = fromBronx ? convert(ref.read(buf, len - read)) : tls->read(buf, len - read);
                check_tls(!s.failed, tls->error(), "read application data");
                read += s.bytes;
                progress |= s.bytes != 0;
            }
            return TlsRound{progress, sent == len && read == len};
        });
        check(data == got, "application data differs");
    };
    for(size_t len : {1, 16383, 16384, 16385}){
        transfer(len, true);
        transfer(len, false);
    }
    if(version == TLS1_2_VERSION && bronxClient) transfer(1024 * 1024, true);
    check(wantWriteDuringTransfer, "application write did not exercise WANT_WRITE");
    check(forward.highWater() <= fragment && back.highWater() <= 37,
          "transport exceeded fragment limit");
    if(version == TLS1_3_VERSION){
        check(SSL_key_update(ref.ssl(), SSL_KEY_UPDATE_REQUESTED) == 1, "schedule KeyUpdate");
        transfer(16385, false);
        transfer(16385, true);
    }
    if(!bronxClient && version == TLS1_2_VERSION){
        tls->inputEof();
        char byte;
        check(tls->read(&byte, 1).failed && tls->error().why == TlsWhy::Truncated, "bare FIN accepted");
        return;
    }
    if(!bronxClient && version == TLS1_3_VERSION){
        const char payload[] = "record to corrupt";
        check(ref.write(payload, sizeof(payload)).done(), "reference write before corruption");
        back.flip(9);
        drive_tls("corrupt record", [&]{
            bool progress = pump();
            char got[sizeof(payload)];
            auto s = tls->read(got, sizeof(got));
            check(s.bytes == 0, "corrupt record released plaintext");
            if(s.failed) check(tls->error().why == TlsWhy::Protocol, "corrupt record cause");
            return TlsRound{progress, s.failed};
        });
        return;
    }
    ready = refReady = false;
    drive_tls("Bronx shutdown", [&]{
        if(!ready){
            auto s = tls->shutdown();
            check_tls(!s.failed, tls->error(), "Bronx shutdown");
            ready = s.done;
        }
        if(!refReady){
            auto s = convert(ref.shutdown());
            check(!s.failed, "reference shutdown");
            refReady = s.done;
        }
        return TlsRound{pump(), ready && refReady};
    });
    check(tls->info().sentNotify && tls->info().receivedNotify, "close_notify missing");
    char byte;
    check(tls->read(&byte, 1).peerClosed && tls->phase() == TlsPhase::Closed,
          "closed engine did not report authenticated EOF");
}

void handshake_eof(int version, bool bronxClient){
    constexpr size_t cap = 256;
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto cfg = bronxClient ? client_config(pem.client(version)) : server_config(pem.server(version));
    auto tls = engine(cfg, bronxClient ? test_peer() : TlsPeer{}, cap);
    const unsigned char header[] = {22, 3, 3, 0, 32, 1};
    check(tls->putInput(header, sizeof(header)) == sizeof(header), "put partial handshake");
    tls->inputEof();
    tls->inputEof();
    check(tls->inputSpace() == 0, "engine still accepts ciphertext after EOF");
    drive_tls("truncated handshake", [&]{
        auto s = tls->handshake();
        unsigned char buf[cap];
        size_t bytes = tls->takeOutput(buf, sizeof(buf));
        if(s.failed){
            auto e = tls->error();
            check(e.stage == TlsStage::Handshake && e.why == TlsWhy::Truncated
                      && tls->phase() == TlsPhase::Failed, "wrong truncated handshake result");
        }
        return TlsRound{bytes != 0, s.failed};
    });
}

void client_alpn_required(){
    constexpr int version = TLS1_3_VERSION;
    constexpr size_t cap = 17 * 1024;
    TlsFixture fixture(version);
    TestPem pem(fixture);
    auto tls = engine(client_config(pem.client(version)), test_peer(), cap);
    ReferencePeer ref(fixture.server(), cap);
    MemoryTransport c2s(cap, cap), s2c(cap, cap);
    drive_tls("client ALPN required", [&]{
        auto s = tls->handshake();
        check(!s.done, "client accepted missing ALPN");
        if(s.failed){
            check(tls->error().stage == TlsStage::Handshake && tls->error().why == TlsWhy::Protocol,
                  "missing ALPN misclassified");
            return TlsRound{true, true};
        }
        bool progress = c2s.pump(*tls, ref);
        auto peer = ref.handshake();
        check(peer.done() || peer.wantsIo(), "reference peer failed before ALPN check");
        progress |= s2c.pump(ref, *tls);
        return TlsRound{progress, false};
    });
}

}

int main(){
    try{
        bool wantWrite = false;
        bool wantReadWithOutput = false;
        for(int version : {TLS1_2_VERSION, TLS1_3_VERSION}){
            for(bool client : {true, false}){
                cross_check(version, client, wantWrite, wantReadWithOutput);
                handshake_eof(version, client);
                std::printf("PASS BxTls TLS %s %s, fragmented records, control messages and EOF\n",
                            version == TLS1_2_VERSION ? "1.2" : "1.3", client ? "client" : "server");
            }
        }
        check(wantWrite && wantReadWithOutput, "handshakes did not exercise both WANT cases");
        client_alpn_required();
        std::puts("PASS BxTls client ALPN required");
        return 0;
    } catch(const std::exception& error){
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}
