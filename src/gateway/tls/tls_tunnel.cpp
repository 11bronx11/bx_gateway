#include "tls_tunnel.h"
#include "fd_context.h"
#include <algorithm>
#include <cerrno>

namespace bronx::gateway {

using Clock = std::chrono::steady_clock;
using Io = BxIoManager;

TlsTunnel::TlsTunnel(BxSocket::ptr sock, BxTlsStream::ptr tls, BxIoManager& iom)
    : m_sock(std::move(sock)), m_tls(std::move(tls)), m_iom(iom)
    , m_fd(m_sock->getSocket()), m_ctx(FdMgr::GetInstance()->get(m_fd)) {}

TlsTunnel::ptr TlsTunnel::Start(BxSocket::ptr sock, BxTlsStream::ptr tls) {
    auto* iom = Io::Current();
    if(!iom || !sock || !tls || !tls->reusable()) return {};
    auto driver = ptr(new TlsTunnel(std::move(sock), std::move(tls), *iom));
    if(!driver->m_ctx || !iom->post([driver] { driver->run(); })) return {};
    return driver;
}

int TlsTunnel::read(void* buf, size_t len, Clock::time_point due) {
    if(!len) return 0;
    Op op{TlsStage::Read, buf, nullptr, std::min(len, size_t(16384)), due};
    return submit(op);
}

int TlsTunnel::write(const void* buf, size_t len, Clock::time_point due) {
    if(!len) return 0;
    Op op{TlsStage::Write, nullptr, buf, std::min(len, size_t(16384)), due};
    return submit(op);
}

bool TlsTunnel::closeWrite(Clock::time_point due) {
    Op op{TlsStage::Shutdown, nullptr, nullptr, 0, due};
    return submit(op) == 0;
}

int TlsTunnel::submit(Op& op) {
    std::unique_lock lock(m_mutex);
    auto& slot = op.stage == TlsStage::Read ? m_read : m_write;
    if(m_finished && m_clean) {
        if(op.stage != TlsStage::Write) return 0;
        SetFiberErrno(EPIPE);
        return -1;
    }
    if(m_cancelled || m_finished || slot) {
        SetFiberErrno(slot ? EBUSY : ECANCELED);
        return -1;
    }
    slot = &op;
    ++m_epoch;
    m_ready.notify_one();
    m_done.wait(lock, [&] { return op.done; });
    if(op.error) SetFiberErrno(op.error);
    return op.result;
}

void TlsTunnel::signal() {
    std::lock_guard lock(m_mutex);
    ++m_epoch;
    m_ready.notify_one();
}

void TlsTunnel::complete(Op& op, int result, int error) {
    std::lock_guard lock(m_mutex);
    (op.stage == TlsStage::Read ? m_read : m_write) = nullptr;
    op.result = result;
    op.error = error;
    op.done = true;
    m_done.notify_all();
}

void TlsTunnel::cancel() {
    {
        std::lock_guard lock(m_mutex);
        m_cancelled = true;
        ++m_epoch;
        m_ready.notify_one();
    }
    m_tls->close();
}

void TlsTunnel::join() {
    std::unique_lock lock(m_mutex);
    m_done.wait(lock, [&] { return m_finished; });
}

int TlsTunnel::wait(unsigned int events, Clock::time_point due, uint64_t epoch) {
    auto weak = weak_from_this();
    const auto readGen = m_ctx->getCancelGen(false);
    const auto writeGen = m_ctx->getCancelGen(true);
    struct Event {
        BxIoManager& iom;
        int fd;
        BxFdCtx& ctx;
        unsigned int armed = 0;
        ~Event() {
            std::lock_guard lock(ctx.eventMutex());
            if(ctx.isClose()) return;
            for(auto event : {Io::EV_IN, Io::EV_OUT, Io::EV_HUP}) {
                if(armed & event) iom.dropEvent(fd, event);
            }
        }
    } registration{m_iom, m_fd, *m_ctx};
    for(auto event : {Io::EV_IN, Io::EV_OUT, Io::EV_HUP}) {
        if(!(events & event)) continue;
        if(m_iom.armEvent(m_fd, event, [weak] {
            if(auto driver = weak.lock()) driver->signal();
        }, m_ctx) != 0) return GetFiberErrno();
        registration.armed |= event;
    }

    BxTimer::ptr timer;
    if(due != Clock::time_point::max()) {
        using namespace std::chrono;
        auto delay = ceil<milliseconds>(due.time_since_epoch())
                   - floor<milliseconds>(Clock::now().time_since_epoch());
        timer = m_iom.addTimer(std::max(delay, milliseconds::zero()).count(), [weak] {
            if(auto driver = weak.lock()) driver->signal();
        });
    }
    struct Timer {
        BxTimer::ptr timer;
        ~Timer() { if(timer) timer->cancel(); }
    } deadline{std::move(timer)};

    std::unique_lock lock(m_mutex);
    m_ready.wait(lock, [&] { return m_cancelled || m_epoch != epoch || m_ctx->isClose(); });
    if(m_cancelled || m_ctx->isClose() || readGen != m_ctx->getCancelGen(false)
            || writeGen != m_ctx->getCancelGen(true)) return ECANCELED;
    return 0;
}

void TlsTunnel::finish(int error, TlsStage stage) {
    if(error) m_tls->fail(stage, error);
    std::lock_guard lock(m_mutex);
    for(auto* op : {m_read, m_write}) {
        if(!op) continue;
        op->result = error || op->stage == TlsStage::Write ? -1 : 0;
        op->error = error ? error : op->stage == TlsStage::Write ? EPIPE : 0;
        op->done = true;
    }
    m_read = m_write = nullptr;
    m_clean = !error;
    m_finished = true;
    m_done.notify_all();
}

void TlsTunnel::run() {
    std::array<unsigned char, 17 * 1024> wire;
    std::array<unsigned char, 4096> input;
    size_t begin = 0, end = 0;
    Op* active = nullptr;
    Op* deferredRead = nullptr;
    TlsStep readStep;
    TlsStep step;
    bool stepped = false;
    bool writeClosed = false;
    bool readClosed = false;
    bool preferRead = false;
    bool inputEof = false;
    unsigned int work = 0;
    int error = 0;
    TlsStage stage = TlsStage::Read;
    auto& tls = *m_tls->tls_;
    auto receive = [&](size_t space) {
        std::lock_guard lock(m_ctx->eventMutex());
        if(m_ctx->isClose()) return -ECANCELED;
        int n = ::recv(m_fd, input.data(), space, MSG_DONTWAIT);
        return n < 0 ? -GetFiberErrno() : n;
    };

    try {
        for(;;) {
            Op* read;
            Op* write;
            uint64_t epoch;
            {
                std::lock_guard lock(m_mutex);
                if(m_cancelled || m_ctx->isClose()) { error = ECANCELED; break; }
                read = m_read;
                write = m_write;
                epoch = m_epoch;
            }
            if(!active && readClosed && writeClosed) break;
            auto due = std::min(read ? read->due : Clock::time_point::max(),
                                write ? write->due : Clock::time_point::max());
            if(Clock::now() >= due) {
                stage = read && read->due == due ? read->stage : write->stage;
                error = ETIMEDOUT;
                break;
            }
            if(++work == 64) {
                auto fiber = BxFiber::Current();
                if(!m_iom.post(fiber)) { error = ECANCELED; break; }
                fiber->yield();
                work = 0;
            }
            if(!active) {
                if(read && readClosed) { complete(*read, 0); continue; }
                if(write && (writeClosed || (readClosed && tls.info().version == TlsVersion::V12
                        && write->stage == TlsStage::Write))) {
                    const bool shutdown = write->stage == TlsStage::Shutdown;
                    complete(*write, shutdown ? 0 : -1, shutdown ? 0 : EPIPE);
                    continue;
                }
                active = read && preferRead ? read : write ? write : read;
                if(!active) {
                    if((error = wait(Io::EV_HUP, due, epoch))) break;
                    continue;
                }
                stage = active->stage;
            }
            if(!stepped) {
                switch(stage) {
                    case TlsStage::Read: step = tls.read(active->out, active->len); break;
                    case TlsStage::Write: step = tls.write(active->in, active->len); break;
                    case TlsStage::Shutdown: step = tls.shutdown(); break;
                    default: break;
                }
                if(step.failed) {
                    m_tls->error_ = tls.error();
                    error = m_tls->error_.sysError ? m_tls->error_.sysError : EPROTO;
                    break;
                }
                stepped = true;
            }
            if(step.output) {
                if(begin == end) {
                    begin = 0;
                    end = tls.takeOutput(wire.data(), wire.size());
                }
                if(end) {
                    int sent;
                    {
                        std::lock_guard lock(m_ctx->eventMutex());
                        if(m_ctx->isClose()) { error = ECANCELED; break; }
                        sent = ::send(m_fd, wire.data() + begin, end - begin, MSG_DONTWAIT | MSG_NOSIGNAL);
                        if(sent < 0) error = GetFiberErrno();
                    }
                    if(sent > 0) {
                        if(size_t(sent) < end - begin) ++m_tls->stats_.shortWrites;
                        begin += sent;
                        continue;
                    }
                    if(error == EINTR) { error = 0; continue; }
                    if(error == EAGAIN || error == EWOULDBLOCK) {
                        if(read && !readClosed && !deferredRead && stage == TlsStage::Write
                                && step.done && !tls.pendingOutput()) {
                            // SSL accepted the write. Only its ciphertext is blocked.
                            // A read can now consume input without retrying the write.
                            readStep = tls.read(read->out, read->len);
                            if(readStep.failed) {
                                stage = TlsStage::Read;
                                m_tls->error_ = tls.error();
                                error = m_tls->error_.sysError ? m_tls->error_.sysError : EPROTO;
                                break;
                            }
                            if(readStep.output || readStep.want == TlsWant::Output
                                    || (readStep.peerClosed && tls.info().version == TlsVersion::V12)) {
                                deferredRead = read;
                            } else if(readStep.done || readStep.peerClosed) {
                                if(readStep.peerClosed) readClosed = true;
                                complete(*read, int(readStep.bytes));
                                continue;
                            }
                        }
                        unsigned int events = Io::EV_OUT;
                        auto space = std::min(input.size(), tls.inputSpace());
                        // A pending SSL write must retry its original step. Feed
                        // input without re-entering SSL while the TCP send is blocked.
                        if(read && !inputEof && space) {
                            int got = receive(space);
                            if(got > 0) {
                                if(tls.putInput(input.data(), got) != size_t(got)) {
                                    error = EPROTO;
                                    break;
                                }
                                continue;
                            }
                            if(got == 0) {
                                tls.inputEof();
                                inputEof = true;
                            } else if(got == -EINTR) {
                                continue;
                            } else if(got == -EAGAIN || got == -EWOULDBLOCK) {
                                events |= Io::EV_IN;
                            } else {
                                error = -got;
                                break;
                            }
                        }
                        ++m_tls->stats_.waits;
                        if(!(error = wait(events, due, epoch))) continue;
                    }
                    if(!error) error = EPIPE;
                    break;
                }
                step.output = false;
            }
            if(stage == TlsStage::Shutdown && step.want != TlsWant::Output && tls.info().sentNotify) {
                m_tls->flushedNotify_ = true;
                writeClosed = true;
                if(tls.info().receivedNotify) readClosed = true;
            }
            if(step.done || step.peerClosed || (stage == TlsStage::Shutdown && writeClosed)) {
                if(stage == TlsStage::Read && step.peerClosed) {
                    readClosed = true;
                    if(!writeClosed && tls.info().version == TlsVersion::V12) {
                        // TLS 1.2 closes both directions on receipt of close_notify.
                        stage = TlsStage::Shutdown;
                        stepped = false;
                        continue;
                    }
                }
                preferRead = stage != TlsStage::Read;
                const bool failedWrite = stage == TlsStage::Write && step.peerClosed;
                complete(*active, failedWrite ? -1 : int(step.bytes), failedWrite ? EPIPE : 0);
                active = nullptr;
                stepped = false;
                if(deferredRead) {
                    active = deferredRead;
                    deferredRead = nullptr;
                    stage = TlsStage::Read;
                    step = readStep;
                    step.output = false;
                    stepped = true;
                }
                continue;
            }
            if(step.want == TlsWant::Output) {
                stepped = false;
                continue;
            }
            size_t space = std::min(input.size(), tls.inputSpace());
            if(step.want != TlsWant::Input || !space) { error = EPROTO; break; }
            int got = receive(space);
            if(got > 0) {
                if(tls.putInput(input.data(), got) != size_t(got)) { error = EPROTO; break; }
                stepped = false;
                continue;
            }
            if(got == 0) {
                tls.inputEof();
                inputEof = true;
                stepped = false;
                continue;
            }
            error = -got;
            if(error == EINTR) { error = 0; continue; }
            if(error == EAGAIN || error == EWOULDBLOCK) {
                // A read WANT_READ without output may yield to the reverse plaintext write.
                if(stage == TlsStage::Read) {
                    active = nullptr;
                    stepped = false;
                    preferRead = false;
                    if(write) { error = 0; continue; }
                }
                ++m_tls->stats_.waits;
                if(!(error = wait(Io::EV_IN, due, epoch))) continue;
            }
            break;
        }
    } catch(const std::exception&) {
        error = ENOMEM;
    }
    finish(readClosed && writeClosed ? 0 : error ? error : ECANCELED, stage);
}

}
