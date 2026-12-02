#include "reference_peer.h"
#include "scripted_stream.h"
#include "tls_loopback.h"
#include "tls_priv.h"
#include "fd_context.h"
#include "util.h"

#include <array>
#include <barrier>
#include <cstdio>
#include <cstring>
#include <jwt-cpp/jwt.h>
#include <numeric>
#include <thread>

using namespace bronx;
using namespace bronx_test;
using namespace std::chrono_literals;

namespace{

class ScriptIo final: public TlsIo{
public:
    explicit ScriptIo(SSL_CTX* ctx): peer_(ctx, 17 * 1024){}

    Result read(void* buf, size_t len) override{
        if(script_){
            auto result = script_->read(buf, len);
            return {result.count, result.error};
        }
        advance();
        int n = peer_.takeOutput(buf, std::min(len, size_t(37)));
        return {n ? n : -1, n ? 0 : EAGAIN};
    }

    Result write(const void* buf, size_t len) override{
        if(!script_){
            int n = peer_.putInput(buf, len);
            check(size_t(n) == len, "reference BIO rejected handshake wire");
            advance();
            return {n};
        }
        auto bytes = static_cast<const unsigned char*>(buf);
        if(expected_.empty()) expected_.assign(bytes, bytes + len);
        const size_t offset = script_->sent().size();
        check(offset + len == expected_.size() && std::memcmp(bytes, expected_.data() + offset, len) == 0,
              "driver changed or replayed pending ciphertext");
        auto result = script_->write(buf, len);
        return {result.count, result.error};
    }

    int wait(bool write, BxTlsStream::TimePoint due) override{
        if(!script_) throw std::logic_error("unexpected handshake wait");
        check(due > std::chrono::steady_clock::now(), "operation arrived at expired wait");
        return script_->wait(write ? ScriptedStream::Op::WaitWrite : ScriptedStream::Op::WaitRead).error;
    }

    int stopped() const override { return closeCount_ ? ECANCELED : 0; }
    int64_t timeout(bool) const override { return -1; }
    void close() override { ++closeCount_; }

    void start(std::vector<ScriptedStream::Action> actions, std::vector<unsigned char> input = {}){
        check(ready_, "reference did not finish handshake");
        script_ = std::make_unique<ScriptedStream>(std::move(actions), std::move(input));
    }

    const ScriptedStream& script() const { return *script_; }
    ReferencePeer& peer() { return peer_; }
    size_t closeCount() const { return closeCount_; }

private:
    void advance(){
        if(ready_) return;
        auto s = peer_.handshake();
        check(s.done() || s.wantsIo(), "reference handshake before scripted write");
        ready_ = s.done();
    }

    ReferencePeer peer_;
    bool ready_ = false;
    size_t closeCount_ = 0;
    std::unique_ptr<ScriptedStream> script_;
    std::vector<unsigned char> expected_;
};

void scripted_write(int err, int waitError = 0){
    using Op = ScriptedStream::Op;
    TlsFixture fixture(TLS1_2_VERSION);
    TestPem pem(fixture);
    auto cfg = pem.client(TLS1_2_VERSION);
    cfg.policy.allowNoAlpn = true;
    auto io = std::make_unique<ScriptIo>(fixture.server());
    auto* script = io.get();
    auto tls = TlsIo::MakeStream(std::move(io), engine(client_config(cfg), test_peer(), 17 * 1024), 1s);
    tls_handshake(*tls);
    const auto last = err ? ScriptedStream::Result{-1, err} : ScriptedStream::Result{4096};
    std::vector<ScriptedStream::Action> actions{
        {Op::Write, {137}}, {Op::Write, {-1, EAGAIN}}, {Op::WaitWrite, {0, waitError}}
    };
    if(!waitError){
        actions.insert(actions.end(), {{Op::Write, {-1, EINTR}}, {Op::Write, {200}}, {Op::Write, last}});
    }
    script->start(std::move(actions));
    std::array<unsigned char, 2048> data{};
    std::iota(data.begin(), data.end(), 0u);
    int n = tls->write(data.data(), data.size());
    check(script->script().done(), "short write left script actions");
    auto sent = script->script().sent();
    if(err || waitError){
        check(n == -1 && sent.size() == (waitError ? 137 : 337) && !tls->reusable(),
              "partial ciphertext reported application success");
        const int expected = waitError ? waitError : err;
        const auto why = waitError == ETIMEDOUT ? TlsWhy::Timeout
                      : waitError == ECANCELED ? TlsWhy::Cancelled : TlsWhy::Io;
        check(tls->error().stage == TlsStage::Write && tls->error().why == why
                  && tls->error().sysError == expected && GetFiberErrno() == expected, "short write lost error");
        check(tls->write(data.data(), data.size()) == -1 && GetFiberErrno() == expected,
              "failed stream attempted another write");
    } else {
        check(n == int(data.size()) && tls->reusable(), "short write did not commit full plaintext");
        auto& peer = script->peer();
        check(peer.putInput(sent.data(), sent.size()) == sent.size(), "feed written ciphertext to peer");
        std::array<unsigned char, 2048> got{};
        auto read = peer.read(got.data(), got.size());
        check(read.done() && read.bytes == data.size() && got == data, "written plaintext differs");
    }
    tls->close();
    tls->close();
    check(script->closeCount() == 1, "close was not idempotent");
}

void scripted_read(bool notify){
    using Op = ScriptedStream::Op;
    TlsFixture fixture(TLS1_2_VERSION);
    TestPem pem(fixture);
    auto cfg = pem.client(TLS1_2_VERSION);
    cfg.policy.allowNoAlpn = true;
    auto io = std::make_unique<ScriptIo>(fixture.server());
    auto* script = io.get();
    auto tls = TlsIo::MakeStream(std::move(io), engine(client_config(cfg), test_peer(), 17 * 1024), 1s);
    tls_handshake(*tls);

    const char data[] = "authenticated data before end-of-stream";
    auto& peer = script->peer();
    check(peer.write(data, sizeof(data)).bytes == sizeof(data), "generate reference ciphertext");
    if(notify) peer.shutdown();
    std::vector<unsigned char> wire(peer.pendingOutput());
    check(peer.takeOutput(wire.data(), wire.size()) == wire.size(), "drain reference ciphertext");
    std::vector<ScriptedStream::Action> actions{
        {Op::Read, {4}}, {Op::Read, {-1, EINTR}}, {Op::Read, {-1, EAGAIN}},
        {Op::WaitRead, {0}}, {Op::Read, {int(wire.size() - 4)}}
    };
    if(!notify) actions.push_back({Op::Read, {0}});
    script->start(std::move(actions), std::move(wire));

    char got[sizeof(data)]{};
    check(tls->read(got, 1) == 1, "short plaintext read did not honor output length");
    check(tls->readExact(got + 1, sizeof(got) - 1) == int(sizeof(got) - 1)
              && std::memcmp(got, data, sizeof(got)) == 0, "scripted read lost plaintext");
    char byte;
    int n = tls->read(&byte, 1);
    check(script->script().done() && !tls->reusable(), "read termination left reusable stream or unread steps");
    if(notify){
        check(n == 0 && tls->info().receivedNotify && tls->error().why == TlsWhy::None,
              "close_notify did not produce clean EOF");
    } else {
        check(n == -1 && !tls->info().receivedNotify && tls->error().stage == TlsStage::Read
                  && tls->error().why == TlsWhy::Truncated, "bare FIN did not report truncation");
    }
}

void loopback(){
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto server = server_config(pem.server(TLS1_3_VERSION));
    auto client = client_config(pem.client(TLS1_3_VERSION));
    BronxLoopback listener;
    const auto alive = BxFiber::AliveCount();
    {
        BxIoManager iom(2, "tls");
        auto serve = tls_task(iom, [&]{
            auto tls = stream(listener.accept(), server);
            tls_handshake(*tls);
            std::vector<unsigned char> data(65539);
            check(tls->readExact(data.data(), data.size()) == int(data.size()), "server readExact");
            check(tls->writeExact(data.data(), data.size()) == int(data.size()), "server writeExact");
            tls_shutdown(*tls);
        });
        auto request = tls_task(iom, [&]{
            auto sock = listener.connect();
            auto tls = stream(sock, client, test_peer());
            tls_handshake(*tls);
            std::vector<unsigned char> data(65539), received(data.size());
            std::iota(data.begin(), data.end(), 0u);
            check(tls->write(data.data(), data.size()) == 16384, "write exceeded a record");
            check(tls->writeExact(data.data() + 16384, data.size() - 16384) == int(data.size() - 16384),
                  "client writeExact");
            check(tls->readExact(received.data(), received.size()) == int(received.size())
                    && data == received, "wrong echoed data");
            unsigned char c;
            check(tls->read(&c, 1) == 0, "expected close_notify");
            tls_shutdown(*tls);
            check(tls->info().flushedNotify && !tls->reusable(), "closed stream state");
        });
        request.get();
        serve.get();
        check(iom.getPendingEventCount() == 0, "loopback left event registrations");
    }
    check(BxFiber::AliveCount() == alive, "loopback left Fibers");
}

void timeout(){
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto client = client_config(pem.client(TLS1_3_VERSION));
    BronxLoopback listener;
    BxIoManager iom(2, "tls-timeout");
    auto request = tls_task(iom, [&]{
        auto tls = stream(listener.connect(), client, test_peer());
        auto start = std::chrono::steady_clock::now();
        check(!tls->handshake(start + 150ms), "incomplete peer handshake succeeded");
        check(tls->error().why == TlsWhy::Timeout && GetFiberErrno() == ETIMEDOUT, "wrong timeout result");
        auto elapsed = std::chrono::steady_clock::now() - start;
        check(elapsed >= 150ms && elapsed < 400ms, "handshake deadline moved after incoming fragments");
    });
    auto peer = tls_task(iom, [&]{
        auto sock = listener.accept();
        // A record header followed by a deliberately incomplete handshake fragment.
        const std::array<unsigned char, 5> header{22, 3, 3, 1, 0};
        size_t sent = 0;
        for(size_t i = 0; i < 30; ++i){
            const unsigned char byte = i < header.size() ? header[i] : 0;
            if(sock->send(&byte, 1, MSG_DONTWAIT | MSG_NOSIGNAL) != 1) break;
            ++sent;
            usleep(20000);
        }
        return sent;
    });
    request.get();
    check(peer.get() >= 3, "peer did not trigger repeated handshake read readiness");
    check(iom.getPendingEventCount() == 0, "timeout left an event registration");
}

void established_close(){
    using Clock = std::chrono::steady_clock;
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto client = client_config(pem.client(TLS1_3_VERSION));
    auto server = server_config(pem.server(TLS1_3_VERSION));
    const auto fds = []{
        const std::filesystem::directory_iterator end;
        return std::distance(std::filesystem::directory_iterator("/proc/self/fd"), end);
    };
    const auto fdCount = fds();
    const auto fiberCount = BxFiber::AliveCount();
    {
        BronxLoopback listener;
        BxIoManager iom(2, "tls-close");
        for(auto stage : {TlsStage::Read, TlsStage::Write, TlsStage::Shutdown}){
            auto accept = tls_task(iom, [&]{
                auto sock = listener.accept();
                if(stage == TlsStage::Write){
                    check(sock->setOption(SOL_SOCKET, SO_RCVBUF, 4096), "limit peer receive buffer");
                }
                auto peer = stream(sock, server);
                tls_handshake(*peer);
                return peer;
            });
            auto connect = tls_task(iom, [&]{
                auto sock = listener.connect();
                if(stage == TlsStage::Write){
                    check(sock->setOption(SOL_SOCKET, SO_SNDBUF, 4096), "limit TLS send buffer");
                }
                auto tls = stream(sock, client, test_peer());
                tls_handshake(*tls);
                return tls;
            });
            auto tls = connect.get();
            auto peer = accept.get();
            if(stage == TlsStage::Shutdown){
                tls_task(iom, [&]{
                    auto due = Clock::now() + 75ms;
                    check(!tls->shutdown(due) && Clock::now() >= due, "shutdown ignored its deadline");
                    auto e = tls->error();
                    check(e.stage == TlsStage::Shutdown && e.why == TlsWhy::Timeout
                              && GetFiberErrno() == ETIMEDOUT, "wrong shutdown timeout");
                    auto info = tls->info();
                    check(info.sentNotify && info.flushedNotify && !info.receivedNotify,
                          "shutdown timeout lost close_notify state");
                }).get();
                tls_task(iom, [&]{
                    char byte;
                    check(peer->read(&byte, 1) == 0 && peer->info().receivedNotify,
                          "peer did not receive close_notify before TCP close");
                }).get();
            } else {
                std::promise<BxFiber::ptr> started;
                auto running = started.get_future();
                auto operation = tls_task(iom, [&]{
                    started.set_value(BxFiber::Current());
                    char block[16384]{};
                    int n;
                    if(stage == TlsStage::Read){
                        n = tls->read(block, sizeof(block));
                    } else {
                        unsigned int records = 0;
                        while((n = tls->write(block, sizeof(block))) == int(sizeof(block))){
                            check(++records < 256, "peer received 4 MiB without reading");
                        }
                    }
                    check(n == -1 && GetFiberErrno() == ECANCELED, "close did not cancel established I/O");
                    auto e = tls->error();
                    check(e.stage == stage && e.why == TlsWhy::Cancelled, "wrong established I/O cancellation");
                });
                auto fiber = running.get();
                const auto due = tls_due();
                auto parked = [&]{
                    return fiber->getState() == BxFiber::SUSPENDED && iom.getPendingEventCount() == 1;
                };
                while(!parked() && Clock::now() < due){
                    std::this_thread::sleep_for(1ms);
                }
                const bool sawWait = parked();
                tls->close();
                operation.get();
                check(sawWait, "established I/O did not park");
            }
            check(!tls->reusable() && iom.getPendingEventCount() == 0,
                  "closed TLS connection left reusable state or an event");
        }
    }
    check(BxFiber::AliveCount() == fiberCount && fds() == fdCount, "TLS close leaked Fibers or fds");
}

void cancel(bool migrate){
    TlsFixture fixture(TLS1_3_VERSION);
    TestPem pem(fixture);
    auto client = client_config(pem.client(TLS1_3_VERSION));
    BronxLoopback listener;
    BxIoManager iom(2, "tls-cancel");
    std::array<int, 2> workers{};
    std::barrier ready(3);
    for(int i = 0; i < 2; ++i){
        iom.post([&, i]{ workers[i] = GetThreadId(); ready.arrive_and_wait(); });
    }
    ready.arrive_and_wait();
    struct Pending { BxSocket::ptr sock; BxTlsStream::ptr tls; BxFiber::ptr fiber; };
    std::promise<Pending> pending;
    auto future = pending.get_future();
    auto request = tls_task(iom, [&]{
        auto sock = listener.connect();
        auto tls = stream(sock, client, test_peer());
        pending.set_value({sock, tls, BxFiber::Current()});
        check(!tls->handshake(tls_due()), "cancelled handshake succeeded");
        check(tls->error().why == TlsWhy::Cancelled && GetFiberErrno() == ECANCELED,
              "wrong cancellation result");
        check(!tls->error().ncode && !tls->error().verify, "transport error picked up OpenSSL state");
        if(migrate) check(GetThreadId() == workers[1], "TLS Fiber did not migrate");
    }, workers[0]);
    auto accepted = tls_task(iom, [&]{ return listener.accept(); });
    auto peer = accepted.get();
    check(future.wait_for(3s) == std::future_status::ready, "client did not start handshake");
    auto wait = future.get();
    auto due = tls_due();
    while((wait.fiber->getState() != BxFiber::SUSPENDED || !iom.getPendingEventCount())
            && std::chrono::steady_clock::now() < due){
        std::this_thread::sleep_for(1ms);
    }
    check(wait.fiber->getState() == BxFiber::SUSPENDED, "client did not park in TLS wait");
    if(migrate){
        int fd = wait.sock->getSocket();
        check(iom.dropEvent(fd, BxIoManager::EV_IN), "detach TLS read wait");
        FdMgr::GetInstance()->get(fd)->bumpCancelGen(false);
        auto poison = tls_task(iom, []{
            const jwt::algorithm::hs256 algo{"tls-test-key"};
            auto token = jwt::create().set_subject("tls-test").sign(algo);
            jwt::verify().allow_algorithm(algo).verify(jwt::decode(token));
            ERR_raise(ERR_LIB_USER, 11);
            SetFiberErrno(EIO);
        }, workers[1]);
        poison.get();
        iom.post(wait.fiber, workers[1]);
    } else {
        wait.tls->close();
    }
    request.get();
    check(iom.getPendingEventCount() == 0, "cancel left an event registration");
}

}

int main(){
    try{
        scripted_write(0);
        scripted_write(EPIPE);
        scripted_write(0, ETIMEDOUT);
        scripted_write(0, ECANCELED);
        scripted_read(true);
        scripted_read(false);
        std::puts("PASS scripted short I/O, retry and authenticated EOF");
        loopback();
        timeout();
        cancel(false);
        cancel(true);
        established_close();
        std::puts("PASS BxTlsStream loopback, deadlines, worker migration and close cleanup");
        return 0;
    } catch(const std::exception& error){
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}
