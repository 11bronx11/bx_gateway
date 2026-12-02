#include "memory_transport.h"
#include "reference_peer.h"
#include "scripted_stream.h"
#include "test_controller.h"
#include "tls_fixture.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <openssl/err.h>
#include <poll.h>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace bronx_test {
namespace {

void check(bool ok, const char* what) {
    if(!ok) throw std::runtime_error(what);
}

void check_step(const PeerStep& step, const char* phase) {
    if(step.done() || step.wantsIo()) return;
    char error[256]{};
    if(step.code) ERR_error_string_n(step.code, error, sizeof(error));
    throw std::runtime_error(std::string(phase) + " SSL error "
                             + std::to_string(step.error) + " " + error);
}

std::vector<unsigned char> payload(size_t len) {
    std::mt19937 random(21);
    std::vector<unsigned char> data(len);
    for(auto& byte : data) byte = static_cast<unsigned char>(random());
    return data;
}

struct Link {
    ReferencePeer client;
    ReferencePeer server;
    MemoryTransport c2s;
    MemoryTransport s2c;
    bool wantWrite = false;
    bool wantReadWithOutput = false;

    Link(const TlsFixture& fixture, size_t bio, size_t fragment,
         const char* host = TlsFixture::host)
        : client(fixture.client(), bio, host)
        , server(fixture.server(), bio)
        , c2s(bio, fragment)
        , s2c(bio, fragment) {
    }

    bool pump() {
        const bool forward = c2s.pump(client, server);
        const bool back = s2c.pump(server, client);
        return forward || back;
    }

    PeerStep step(ReferencePeer& peer) {
        const auto out = peer.handshake();
        wantWrite |= out.error == SSL_ERROR_WANT_WRITE;
        wantReadWithOutput |= out.error == SSL_ERROR_WANT_READ && peer.pendingOutput() > 0;
        return out;
    }

    long handshake() {
        bool clientDone = false;
        bool serverDone = false;
        long verify = X509_V_OK;
        drive_tls("reference handshake", [&] {
            bool progress = false;
            if(!clientDone) {
                const auto out = step(client);
                if(out.error == SSL_ERROR_SSL && client.verifyResult() != X509_V_OK) {
                    verify = client.verifyResult();
                    return TlsRound{true, true};
                }
                check_step(out, "client handshake");
                progress = clientDone = out.done();
            }
            progress |= c2s.pump(client, server);
            if(!serverDone) {
                const auto out = step(server);
                check_step(out, "server handshake");
                serverDone = out.done();
                progress |= serverDone;
            }
            progress |= s2c.pump(server, client);
            return TlsRound{progress, clientDone && serverDone};
        });
        return verify;
    }

    void transfer(ReferencePeer& from, ReferencePeer& to, size_t len) {
        const auto data = payload(len);
        std::vector<unsigned char> got(len);
        bool written = false;
        size_t read = 0;
        drive_tls("reference application data", [&] {
            bool progress = false;
            if(!written) {
                // A WANT retries the original buffer until OpenSSL accepts the write.
                const auto out = from.write(data.data(), data.size());
                check_step(out, "write application data");
                if(out.done()) {
                    check(out.bytes == data.size(), "reference write length");
                    progress = written = true;
                }
            }
            progress |= pump();
            if(read < got.size()) {
                const auto out = to.read(got.data() + read, got.size() - read);
                check_step(out, "read application data");
                read += out.bytes;
                progress |= out.bytes != 0;
            }
            return TlsRound{progress, written && read == got.size()};
        });
        check(data == got, "application data differs");
    }

    void shutdown() {
        bool clientDone = false;
        bool serverDone = false;
        drive_tls("reference shutdown", [&] {
            bool progress = false;
            if(!clientDone) {
                const auto out = client.shutdown();
                if(out.ret != 0) check_step(out, "client shutdown");
                progress = clientDone = out.done();
            }
            progress |= c2s.pump(client, server);
            if(!serverDone) {
                const auto out = server.shutdown();
                if(out.ret != 0) check_step(out, "server shutdown");
                serverDone = out.done();
                progress |= serverDone;
            }
            progress |= s2c.pump(server, client);
            return TlsRound{progress, clientDone && serverDone};
        });
    }
};

void test_fragmented(int version, size_t fragment) {
    TlsFixture fixture(version);
    Link link(fixture, 256, fragment);
    check(link.handshake() == X509_V_OK, "valid certificate rejected");
    check(link.client.version() == version && link.server.version() == version, "negotiated version");
    check(link.wantWrite, "small BIO did not hit WANT_WRITE");
    check(link.wantReadWithOutput, "WANT_READ with pending output was not observed");
    for(size_t len : {1, 16383, 16384, 16385}) {
        link.transfer(link.server, link.client, len);
        link.transfer(link.client, link.server, len);
    }
    check(link.c2s.highWater() <= fragment && link.s2c.highWater() <= fragment,
          "memory transport exceeded its fragment budget");
    link.shutdown();
}

void test_large_transfer() {
    TlsFixture fixture(TLS1_3_VERSION);
    Link link(fixture, 1024, 512);
    check(link.handshake() == X509_V_OK, "large transfer handshake");
    link.transfer(link.client, link.server, 1024 * 1024);
    link.shutdown();
}

void test_identity() {
    TlsFixture valid(TLS1_3_VERSION);
    Link wrong(valid, 256, 37, "wrong.test");
    check(wrong.handshake() == X509_V_ERR_HOSTNAME_MISMATCH, "wrong hostname accepted");
    TlsFixture expired(TLS1_3_VERSION, TlsFixture::Cert::Expired);
    Link old(expired, 256, 37);
    check(old.handshake() == X509_V_ERR_CERT_HAS_EXPIRED, "expired certificate accepted");
}

void test_wire_faults() {
    TlsFixture fixture(TLS1_2_VERSION);
    Link cut(fixture, 256, 37);
    const auto start = cut.client.handshake();
    check(start.wantsIo() && cut.client.pendingOutput() > 37, "incomplete ClientHello setup");
    cut.c2s.pause(true);
    check(!cut.c2s.pump(cut.client, cut.server) && cut.c2s.queued() == 0, "paused wire moved data");
    cut.c2s.pause(false);
    check(cut.c2s.pump(cut.client, cut.server), "missing ClientHello prefix");
    cut.c2s.finish();
    check(cut.c2s.pump(cut.client, cut.server), "missing transport EOF");
    check(cut.server.handshake().error == SSL_ERROR_SSL, "truncated ClientHello accepted");

    Link corrupt(fixture, 256, 37);
    check(corrupt.handshake() == X509_V_OK, "wire corruption setup handshake");
    const auto data = payload(128);
    check(corrupt.client.write(data.data(), data.size()).done(), "wire corruption setup write");
    corrupt.c2s.flip(10);
    std::array<unsigned char, 128> got{};
    drive_tls("corrupted reference record", [&] {
        const bool progress = corrupt.pump();
        const auto out = corrupt.server.read(got.data(), got.size());
        check(out.bytes == 0, "corrupt record delivered plaintext");
        if(out.error == SSL_ERROR_SSL) return TlsRound{true, true};
        check_step(out, "corrupt record read");
        return TlsRound{progress, false};
    });
}

void wait_for_loopback(int clientFd, const PeerStep& client,
                       int serverFd, const PeerStep& server) {
    auto event = [](const PeerStep& out) {
        return static_cast<short>(out.error == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN);
    };
    pollfd fds[] = {
        {client.done() ? -1 : clientFd, event(client), 0},
        {server.done() ? -1 : serverFd, event(server), 0},
    };
    check(::poll(fds, 2, 500) > 0, "loopback TLS I/O wait expired");
}

void test_loopback() {
    const TlsFixture fixture(TLS1_3_VERSION);
    const Loopback listener;
    const auto sockets = listener.connect();
    const int clientFd = sockets.first.get();
    const int serverFd = sockets.second.get();
    auto client = ReferencePeer::onSocket(fixture.client(), clientFd, TlsFixture::host);
    auto server = ReferencePeer::onSocket(fixture.server(), serverFd);

    PeerStep helloClient;
    PeerStep helloServer;
    drive_tls("loopback handshake", [&] {
        if(!helloClient.done()) helloClient = client.handshake();
        if(!helloServer.done()) helloServer = server.handshake();
        check_step(helloClient, "loopback client handshake");
        check_step(helloServer, "loopback server handshake");
        if(helloClient.done() && helloServer.done()) return TlsRound{true, true};
        wait_for_loopback(clientFd, helloClient, serverFd, helloServer);
        return TlsRound{true, false};
    });

    const auto data = payload(4096);
    std::vector<unsigned char> got(data.size());
    size_t read = 0;
    PeerStep sent;
    drive_tls("loopback application data", [&] {
        if(!sent.done()) sent = client.write(data.data(), data.size());
        check_step(sent, "loopback write");
        const auto out = server.read(got.data() + read, got.size() - read);
        check_step(out, "loopback read");
        read += out.bytes;
        if(read == got.size() && sent.done()) return TlsRound{true, true};
        if(!out.done()) wait_for_loopback(clientFd, sent, serverFd, out);
        return TlsRound{true, false};
    });
    check(sent.bytes == data.size() && got == data, "loopback application data differs");

    PeerStep closeClient;
    PeerStep closeServer;
    drive_tls("loopback shutdown", [&] {
        if(!closeClient.done()) closeClient = client.shutdown();
        if(!closeServer.done()) closeServer = server.shutdown();
        if(closeClient.ret != 0) check_step(closeClient, "loopback client shutdown");
        if(closeServer.ret != 0) check_step(closeServer, "loopback server shutdown");
        if(closeClient.done() && closeServer.done()) return TlsRound{true, true};
        wait_for_loopback(clientFd, closeClient, serverFd, closeServer);
        return TlsRound{true, false};
    });
}

void test_script() {
    using Op = ScriptedStream::Op;
    const auto data = payload(4096);
    ScriptedStream stream({
        {Op::Read, {3}},
        {Op::Read, {0}},
        {Op::Write, {100}},
        {Op::Write, {37}},
        {Op::Write, {-1, EAGAIN}},
        {Op::WaitWrite, {0}},
        {Op::Write, {-1, EPIPE}},
    }, {0, 128, 255});
    std::array<unsigned char, 3> got{};
    check(stream.read(got.data(), got.size()).count == 3
          && got == std::array<unsigned char, 3>{0, 128, 255}, "scripted input");
    check(stream.read(got.data(), got.size()).count == 0, "scripted EOF");
    check(stream.write(data.data(), data.size()).count == 100, "first short write");
    check(stream.write(data.data() + 100, data.size() - 100).count == 37, "second short write");
    check(stream.write(data.data() + 137, data.size() - 137).error == EAGAIN, "scripted EAGAIN");
    check(stream.wait(Op::WaitWrite).count == 0, "scripted wait");
    check(stream.write(data.data() + 137, data.size() - 137).error == EPIPE, "scripted failure");
    check(stream.sent().size() == 137 && std::equal(stream.sent().begin(), stream.sent().end(),
                                                   data.begin()), "sent bytes differ");
    check(stream.done(), "unused scripted actions");
}

}
}

int main() {
    try {
        bronx_test::test_fragmented(TLS1_2_VERSION, 37);
        std::puts("PASS TLS 1.2 reference handshake, fragmented transfer and shutdown");
        bronx_test::test_fragmented(TLS1_3_VERSION, 1);
        std::puts("PASS TLS 1.3 reference handshake, fragmented transfer and shutdown");
        bronx_test::test_large_transfer();
        std::puts("PASS 1 MiB reference transfer");
        bronx_test::test_identity();
        std::puts("PASS reference hostname and expiration checks");
        bronx_test::test_wire_faults();
        std::puts("PASS paused wire, truncated handshake and corrupt record");
        bronx_test::test_script();
        std::puts("PASS scripted short writes, wait and failure");
        bronx_test::test_loopback();
        std::puts("PASS loopback reference handshake, transfer and shutdown");
    } catch(const std::exception& e) {
        std::fprintf(stderr, "FAIL TLS fixture: %s\n", e.what());
        return 1;
    }
    return 0;
}
