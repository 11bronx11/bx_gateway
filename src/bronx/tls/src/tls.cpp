#include "tls_priv.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <openssl/err.h>

namespace bronx{

struct BxTls::Impl{
    BxTlsConfig::ptr config;
    TlsConnection conn;
    std::unique_ptr<BIO, decltype(&BIO_free)> wire{nullptr, BIO_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};
    TlsPhase phase = TlsPhase::New;
    TlsError error;
    TlsInfo info;
    bool eof = false;

    TlsStep finish(TlsStage stage, int sslError, int sysError, size_t bytes);
    TlsStep fail(TlsError result);
};

TlsStep BxTls::Impl::fail(TlsError result){
    phase = TlsPhase::Failed;
    error = result;
    return {.failed = true};
}

TlsStep BxTls::Impl::finish(TlsStage stage, int sslError, int sysError, size_t bytes){
    TlsError result{stage, TlsWhy::Protocol, sslError, sysError};
    SaveTlsErrors(result);
    TlsStep step;
    step.bytes = bytes;
    step.output = BIO_ctrl_pending(wire.get()) != 0;
    const auto flags = SSL_get_shutdown(ssl.get());
    info.sentNotify = flags & SSL_SENT_SHUTDOWN;
    info.receivedNotify = flags & SSL_RECEIVED_SHUTDOWN;
    switch(sslError){
        case SSL_ERROR_NONE:
            step.done = true;
            break;
        case SSL_ERROR_WANT_READ:
            if(eof && !step.output){
                result.why = TlsWhy::Truncated;
                return fail(result);
            }
            step.want = TlsWant::Input;
            break;
        case SSL_ERROR_WANT_WRITE:
            step.want = TlsWant::Output;
            break;
        case SSL_ERROR_ZERO_RETURN:
            step.peerClosed = true;
            if(stage != TlsStage::Handshake) break;
            return fail(result);
        default:
            result.verify = SSL_get_verify_result(ssl.get());
            if(result.verify != X509_V_OK) result.why = TlsWhy::Verify;
            else if(sslError == SSL_ERROR_SYSCALL && sysError) result.why = TlsWhy::Io;
            return fail(result);
    }
    return step;
}

BxTls::BxTls(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)){
}

BxTls::~BxTls() = default;

std::unique_ptr<BxTls> BxTls::Create(BxTlsConfig::ptr cfg, const TlsPeer& peer,
                                     TlsError& error, size_t bioSize){
    error = {TlsStage::Create, TlsWhy::Resource};
    if(!cfg || !bioSize || bioSize > 17 * 1024) return {};
    auto impl = std::make_unique<Impl>();
    impl->config = std::move(cfg);
    auto& config = *impl->config->impl_;
    ERR_clear_error();
    impl->ssl.reset(SSL_new(config.ctx.get()));
    BIO* sslBio = nullptr;
    BIO* wire = nullptr;
    const auto paired = BIO_new_bio_pair(&sslBio, bioSize, &wire, bioSize);
    std::unique_ptr<BIO, decltype(&BIO_free)> inner(sslBio, BIO_free);
    impl->wire.reset(wire);
    auto* ssl = impl->ssl.get();
    if(!ssl || !paired || !SSL_set_app_data(ssl, &impl->conn)){
        SaveTlsErrors(error);
        return {};
    }
    SSL_set_bio(ssl, inner.get(), inner.get());
    inner.release();
    if(config.cache){
        auto& conn = impl->conn;
        SSL_set_connect_state(ssl);
        if(!SetTlsPeer(ssl, peer, conn)){
            error.why = TlsWhy::Verify;
            SaveTlsErrors(error);
            return {};
        }
        conn.cache = config.cache.get();
        conn.candidate = conn.cache->take(conn.sessionKey);
        if(conn.candidate.session){
            std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>
                session(SSL_SESSION_dup(conn.candidate.session.get()), SSL_SESSION_free);
            impl->info.sessionOffered = session && SSL_set_session(ssl, session.get());
            if(!impl->info.sessionOffered) conn.candidate = {};
        }
    } else {
        SSL_set_accept_state(ssl);
        impl->conn.tickets = &config.tickets;
    }
    ERR_clear_error();
    error = {};
    return std::unique_ptr<BxTls>(new BxTls(std::move(impl)));
}

TlsStep BxTls::handshake(){
    auto& p = *impl_;
    if(p.phase != TlsPhase::New && p.phase != TlsPhase::Handshaking) return {.failed = true};
    if(p.phase == TlsPhase::New && p.conn.candidate.session
            && (p.conn.candidate.due <= TlsClock::now() || p.conn.candidate.validUntil <= std::time(nullptr))){
        SSL_set_session(p.ssl.get(), nullptr);
        p.conn.candidate = {};
        p.info.sessionOffered = false;
    }
    p.phase = TlsPhase::Handshaking;
    ERR_clear_error();
    errno = 0;
    int ret = SSL_do_handshake(p.ssl.get());
    int sysError = errno;
    int sslError = ret == 1 ? SSL_ERROR_NONE : SSL_get_error(p.ssl.get(), ret);
    auto step = p.finish(TlsStage::Handshake, sslError, sysError, 0);
    if(step.done){
        const unsigned char* alpn = nullptr;
        unsigned int len = 0;
        SSL_get0_alpn_selected(p.ssl.get(), &alpn, &len);
        p.info.http11 = len == 8 && std::memcmp(alpn, "http/1.1", len) == 0;
        if(!p.info.http11 && (len != 0 || !p.config->impl_->policy.allowNoAlpn)){
            return p.fail({TlsStage::Handshake, TlsWhy::Protocol});
        }
        p.info.sessionReused = SSL_session_reused(p.ssl.get());
        if(p.conn.cache && p.info.sessionReused && p.conn.candidate.validUntil <= std::time(nullptr)){
            return p.fail({TlsStage::Handshake, TlsWhy::Verify});
        }
        p.info.version = SSL_version(p.ssl.get()) == TLS1_3_VERSION ? TlsVersion::V13 : TlsVersion::V12;
        p.phase = TlsPhase::Established;
    }
    return step;
}

TlsStep BxTls::read(void* buf, size_t len){
    auto& p = *impl_;
    if(p.phase == TlsPhase::Failed) return {.failed = true};
    if(p.phase == TlsPhase::Closed || p.info.receivedNotify) return {.peerClosed = true};
    if(p.phase != TlsPhase::Established && p.phase != TlsPhase::Closing) return {.failed = true};
    if(!len) return {.done = true};
    ERR_clear_error();
    errno = 0;
    size_t bytes = 0;
    int ret = SSL_read_ex(p.ssl.get(), buf, len, &bytes);
    int sysError = errno;
    int sslError = ret == 1 ? SSL_ERROR_NONE : SSL_get_error(p.ssl.get(), ret);
    return p.finish(TlsStage::Read, sslError, sysError, bytes);
}

TlsStep BxTls::write(const void* buf, size_t len){
    auto& p = *impl_;
    if(p.phase != TlsPhase::Established || p.info.sentNotify
            || (p.info.receivedNotify && p.info.version == TlsVersion::V12)){
        return {.failed = true};
    }
    if(!len) return {.done = true};
    ERR_clear_error();
    errno = 0;
    size_t bytes = 0;
    int ret = SSL_write_ex(p.ssl.get(), buf, len, &bytes);
    int sysError = errno;
    int sslError = ret == 1 ? SSL_ERROR_NONE : SSL_get_error(p.ssl.get(), ret);
    return p.finish(TlsStage::Write, sslError, sysError, bytes);
}

TlsStep BxTls::shutdown(){
    auto& p = *impl_;
    if(p.phase == TlsPhase::Closed) return {.done = true, .peerClosed = true};
    if(p.phase != TlsPhase::Established && p.phase != TlsPhase::Closing) return {.failed = true};
    p.phase = TlsPhase::Closing;
    ERR_clear_error();
    errno = 0;
    int ret = SSL_shutdown(p.ssl.get());
    int sysError = errno;
    int sslError = ret >= 0 ? SSL_ERROR_NONE : SSL_get_error(p.ssl.get(), ret);
    auto step = p.finish(TlsStage::Shutdown, sslError, sysError, 0);
    step.done = ret == 1;
    if(step.done) p.phase = TlsPhase::Closed;
    return step;
}

size_t BxTls::inputSpace() const{
    return impl_->eof ? 0 : BIO_ctrl_get_write_guarantee(impl_->wire.get());
}

size_t BxTls::putInput(const void* buf, size_t len){
    len = std::min(len, inputSpace());
    if(!len) return 0;
    int ret = BIO_write(impl_->wire.get(), buf, int(len));
    return ret > 0 ? size_t(ret) : 0;
}

size_t BxTls::takeOutput(void* buf, size_t len){
    len = std::min<size_t>(len, BIO_ctrl_pending(impl_->wire.get()));
    if(!len) return 0;
    int ret = BIO_read(impl_->wire.get(), buf, int(len));
    return ret > 0 ? size_t(ret) : 0;
}

void BxTls::inputEof(){
    if(!impl_->eof){
        impl_->eof = true;
        BIO_shutdown_wr(impl_->wire.get());
    }
}

TlsPhase BxTls::phase() const { return impl_->phase; }
TlsError BxTls::error() const { return impl_->error; }
TlsInfo BxTls::info() const { return impl_->info; }

bool BxTls::pendingInput() const{
    return SSL_has_pending(impl_->ssl.get()) || BIO_ctrl_pending(SSL_get_rbio(impl_->ssl.get()));
}

bool BxTls::pendingOutput() const{
    return BIO_ctrl_pending(impl_->wire.get()) != 0;
}

void BxTls::confirmHandshake(){
    if(impl_->phase == TlsPhase::Established && BIO_ctrl_pending(impl_->wire.get()) == 0){
        ConfirmTlsSession(impl_->ssl.get(), impl_->conn);
    }
}

}
