#include "tls_priv.h"

#include "fd_context.h"
#include "reactor.h"
#include <algorithm>
#include <cerrno>
#include <climits>

namespace bronx{
namespace{

constexpr size_t recordSize = 16 * 1024;
constexpr size_t bufferSize = 17 * 1024;

class SocketIo final: public TlsIo{
public:
    SocketIo(BxSocket::ptr sock, int fd, BxFdCtx::ptr ctx)
        : sock_(std::move(sock)), fd_(fd), ctx_(std::move(ctx)){
    }

    Result read(void* buf, size_t len) override{
        std::lock_guard lock(ctx_->eventMutex());
        if(stopped()) return {-1, ECANCELED};
        int n = ::recv(fd_, buf, len, MSG_DONTWAIT);
        return {n, n < 0 ? GetFiberErrno() : 0};
    }

    Result write(const void* buf, size_t len) override{
        std::lock_guard lock(ctx_->eventMutex());
        if(stopped()) return {-1, ECANCELED};
        int n = ::send(fd_, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        return {n, n < 0 ? GetFiberErrno() : 0};
    }

    int wait(bool write, BxTlsStream::TimePoint due) override{
        auto* iom = BxIoManager::Current();
        if(!iom || BxFiber::CurrentId() == 0) return EPERM;
        auto event = write ? BxIoManager::EV_OUT : BxIoManager::EV_IN;
        auto gen = ctx_->getCancelGen(write);
        if(stopped()) return ECANCELED;
        if(due <= TlsClock::now()) return ETIMEDOUT;

        struct Wait{
            std::mutex mutex;
            bool active = true;
            bool timeout = false;
        };
        auto state = std::make_shared<Wait>();
        if(iom->armEvent(fd_, event, nullptr, ctx_) != 0){
            return stopped() ? ECANCELED : GetFiberErrno();
        }
        BxTimer::ptr timer;
        try{
            using namespace std::chrono;
            // BxTimer stores the registration time rounded down to milliseconds.
            auto remaining = ceil<milliseconds>(due.time_since_epoch())
                           - floor<milliseconds>(TlsClock::now().time_since_epoch());
            auto ms = std::max(remaining, milliseconds::zero()).count();
            timer = iom->addTimer(ms, [state, ctx = ctx_, iom, fd = fd_, event]{
                std::lock_guard active(state->mutex);
                if(!state->active) return;
                // Use the original fd lifetime, even if the number has since been reused.
                std::lock_guard owner(ctx->eventMutex());
                if(!ctx->isClose() && iom->abortEvent(fd, event)) state->timeout = true;
            });
        } catch(const std::bad_alloc&){
            std::lock_guard owner(ctx_->eventMutex());
            if(!ctx_->isClose()) iom->abortEvent(fd_, event);
        }

        BxFiber::Current()->yield();

        if(timer) timer->cancel();
        std::lock_guard active(state->mutex);
        state->active = false;
        if(stopped()) return ECANCELED;
        if(state->timeout) return ETIMEDOUT;
        if(!timer) return ENOMEM;
        return ctx_->getCancelGen(write) != gen ? ECANCELED : 0;
    }

    int stopped() const override{
        return ctx_->isClose() || sock_->getSocket() != fd_ ? ECANCELED : 0;
    }

    int64_t timeout(bool write) const override{
        return ctx_->getTimeout(write ? SO_SNDTIMEO : SO_RCVTIMEO);
    }

    void close() override { sock_->close(); }

private:
    BxSocket::ptr sock_;
    int fd_;
    BxFdCtx::ptr ctx_;
};

void YieldTls(unsigned int& work){
    if(++work < 64) return;
    work = 0;
    if(auto* iom = BxIoManager::Current(); iom && BxFiber::CurrentId()){
        auto fiber = BxFiber::Current();
        iom->post(fiber);
        fiber->yield();
    }
}

}

BxTlsStream::ptr TlsIo::MakeStream(std::unique_ptr<TlsIo> io, std::unique_ptr<BxTls> tls,
                                   std::chrono::milliseconds timeout){
    return BxTlsStream::ptr(new BxTlsStream(std::move(io), std::move(tls), timeout));
}

BxTlsStream::BxTlsStream(std::unique_ptr<TlsIo> io, std::unique_ptr<BxTls> tls,
                         std::chrono::milliseconds timeout)
    : io_(std::move(io)), tls_(std::move(tls)), timeout_(timeout){
}

BxTlsStream::~BxTlsStream(){
    close();
}

BxTlsStream::ptr BxTlsStream::Create(BxSocket::ptr sock, const BxTlsConfig::ptr& cfg,
                                    const TlsPeer& peer, TlsError& error){
    const int fd = sock ? sock->getSocket() : -1;
    auto ctx = fd >= 0 ? FdMgr::GetInstance()->get(fd) : nullptr;
    if(!ctx || !sock->isConnected()){
        error = {TlsStage::Create, TlsWhy::Io, 0, ENOTCONN};
        return {};
    }
    try{
        auto tls = BxTls::Create(cfg, peer, error);
        if(!tls) return {};
        auto io = std::make_unique<SocketIo>(std::move(sock), fd, std::move(ctx));
        return TlsIo::MakeStream(std::move(io), std::move(tls), cfg->ioTimeout());
    } catch(const std::bad_alloc&){
        error = {TlsStage::Create, TlsWhy::Resource, 0, ENOMEM};
        return {};
    }
}

BxTlsStream::TimePoint BxTlsStream::deadline(bool write) const{
    using namespace std::chrono;
    const auto now = TlsClock::now();
    auto ms = io_->timeout(write);
    if(ms <= 0) return now + timeout_;
    return now + std::min(milliseconds(ms), duration_cast<milliseconds>(TimePoint::max() - now));
}

int BxTlsStream::fail(TlsStage stage, int err){
    if(error_.why == TlsWhy::None){
        TlsWhy why = TlsWhy::Io;
        if(err == ECANCELED) why = TlsWhy::Cancelled;
        else if(err == ETIMEDOUT) why = TlsWhy::Timeout;
        else if(err == ENOMEM) why = TlsWhy::Resource;
        error_ = {stage, why, 0, err};
    }
    close();
    SetFiberErrno(err);
    return -1;
}

int BxTlsStream::transfer(bool write, void* buf, size_t len, TimePoint due, unsigned int& work){
    for(;;){
        if(cancelled_ || io_->stopped()) return -ECANCELED;
        if(TlsClock::now() >= due) return -ETIMEDOUT;
        auto result = write ? io_->write(buf, len) : io_->read(buf, len);
        if(result.count >= 0){
            if(write && size_t(result.count) < len) ++stats_.shortWrites;
            return result.count;
        }
        if(result.error == EAGAIN || result.error == EWOULDBLOCK){
            ++stats_.waits;
            if(int err = io_->wait(write, due)) return -err;
        } else if(result.error != EINTR){
            return -(result.error ? result.error : EIO);
        }
        YieldTls(work);
    }
}

int BxTlsStream::drive(TlsStage stage, const void* in, void* out, size_t len, TimePoint due,
                       bool waitForNotify){
    if(error_.why != TlsWhy::None) return fail(stage, error_.sysError ? error_.sysError : EPROTO);

    unsigned int work = 0;
    for(;;){
        if(cancelled_ || io_->stopped()) return fail(stage, ECANCELED);
        if(TlsClock::now() >= due) return fail(stage, ETIMEDOUT);
        TlsStep step;
        switch(stage){
            case TlsStage::Handshake: step = tls_->handshake(); break;
            case TlsStage::Read: step = tls_->read(out, len); break;
            case TlsStage::Write: step = tls_->write(in, len); break;
            case TlsStage::Shutdown: step = tls_->shutdown(); break;
            default: return fail(stage, EINVAL);
        }
        if(step.failed){
            error_ = tls_->error();
            return fail(stage, error_.sysError ? error_.sysError : EPROTO);
        }

        int err = 0;
        if((step.output || step.want == TlsWant::Input) && !buf_){
            buf_.reset(new(std::nothrow) unsigned char[bufferSize]);
            if(!buf_) err = ENOMEM;
        }
        if(step.output && !err){
            while(size_t n = tls_->takeOutput(buf_.get(), bufferSize)){
                for(size_t off = 0; off < n;){
                    int sent = transfer(true, buf_.get() + off, n - off, due, work);
                    if(sent <= 0){
                        err = sent == 0 ? EPIPE : -sent;
                        break;
                    }
                    off += size_t(sent);
                    YieldTls(work);
                }
                if(err) break;
            }
        }
        if(err){
            fail(stage, err);
            // A read may already have delivered authenticated application bytes.
            return stage == TlsStage::Read && step.bytes ? int(step.bytes) : -1;
        }
        if(stage == TlsStage::Shutdown && step.want != TlsWant::Output && tls_->info().sentNotify){
            flushedNotify_ = true;
            if(!waitForNotify) return 0;
        }
        if(step.done || step.peerClosed) return int(step.bytes);

        if(step.want == TlsWant::Input){
            size_t space = std::min(bufferSize, tls_->inputSpace());
            if(!space){
                if(!step.output) return fail(stage, EPROTO);
            } else {
                int n = transfer(false, buf_.get(), space, due, work);
                if(n < 0) return fail(stage, -n);
                if(n == 0) tls_->inputEof();
                else if(tls_->putInput(buf_.get(), n) != size_t(n)) return fail(stage, EPROTO);
            }
        } else if(!step.output && (step.want == TlsWant::Output || stage != TlsStage::Shutdown)){
            return fail(stage, EPROTO);
        }
        YieldTls(work);
    }
}

int BxTlsStream::read(void* buf, size_t len){
    if(!len) return 0;
    if(!established_ && !cancelled_) return fail(TlsStage::Read, ENOTCONN);
    return drive(TlsStage::Read, nullptr, buf, std::min(len, size_t(INT_MAX)), deadline(false));
}

int BxTlsStream::write(const void* buf, size_t len){
    return write(buf, len, deadline(true));
}

int BxTlsStream::write(const void* buf, size_t len, TimePoint due){
    if(!len) return 0;
    if(!established_ && !cancelled_) return fail(TlsStage::Write, ENOTCONN);
    if(tls_->phase() == TlsPhase::Closed || (tls_->info().receivedNotify
            && tls_->info().version == TlsVersion::V12)){
        SetFiberErrno(EPIPE);
        return -1;
    }
    return drive(TlsStage::Write, buf, nullptr, std::min(len, recordSize), due);
}

void BxTlsStream::close(){
    if(!cancelled_.exchange(true)) io_->close();
}

bool BxTlsStream::handshake(TimePoint due){
    if(established_) return !cancelled_ && !io_->stopped();
    if(drive(TlsStage::Handshake, nullptr, nullptr, 0, due) < 0) return false;
    tls_->confirmHandshake();
    established_ = true;
    return true;
}

bool BxTlsStream::shutdown(TimePoint due){
    return drive(TlsStage::Shutdown, nullptr, nullptr, 0, due) >= 0;
}

bool BxTlsStream::closeNotify(TimePoint due){
    if(flushedNotify_ && !cancelled_ && !io_->stopped()) return true;
    return drive(TlsStage::Shutdown, nullptr, nullptr, 0, due, false) >= 0 && flushedNotify_;
}

TlsError BxTlsStream::error() const { return error_; }
TlsInfo BxTlsStream::info() const{
    auto result = tls_->info();
    result.flushedNotify = flushedNotify_;
    return result;
}

bool BxTlsStream::reusable() const{
    return established_ && !cancelled_ && !io_->stopped()
        && tls_->phase() == TlsPhase::Established && !tls_->info().receivedNotify;
}

bool BxTlsStream::checkIdle(){
    if(!reusable()) return false;
    unsigned char byte;
    std::array<unsigned char, 4096> wire;
    // Only accept a clean WANT_READ after processing all immediately available control data.
    for(int i = 0; i < 16; ++i){
        auto step = tls_->read(&byte, 1);
        if(step.failed){
            error_ = tls_->error();
            return false;
        }
        if(step.bytes || step.peerClosed) return false;
        if(step.output){
            while(size_t n = tls_->takeOutput(wire.data(), wire.size())){
                auto sent = io_->write(wire.data(), n);
                if(sent.count != int(n)) return false;
            }
        }
        if(step.want == TlsWant::Output) {
            if(!step.output) return false;
            continue;
        }
        if(step.want != TlsWant::Input) return false;
        size_t space = std::min(wire.size(), tls_->inputSpace());
        if(!space) return false;
        auto got = io_->read(wire.data(), space);
        if(got.count < 0 && (got.error == EAGAIN || got.error == EWOULDBLOCK)){
            if(tls_->pendingInput()) return false;
            buf_.reset();
            return true;
        }
        if(got.count <= 0 || tls_->putInput(wire.data(), got.count) != size_t(got.count)) return false;
    }
    return false;
}

}
