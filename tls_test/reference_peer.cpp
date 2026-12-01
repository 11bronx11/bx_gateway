#include "reference_peer.h"

#include <openssl/err.h>
#include <stdexcept>

namespace bronx_test {

ReferencePeer::ReferencePeer(SSL_CTX* ctx, size_t cap, const char* host)
    : ReferencePeer(ctx, host) {
    BIO* inside = nullptr;
    BIO* wire = nullptr;
    if(cap == 0 || BIO_new_bio_pair(&inside, cap, &wire, cap) != 1) {
        throw std::runtime_error("create reference BIO pair");
    }
    m_wire.reset(wire);
    SSL_set_bio(m_ssl.get(), inside, inside);
}

ReferencePeer ReferencePeer::onSocket(SSL_CTX* ctx, int fd, const char* host) {
    ReferencePeer peer(ctx, host);
    if(SSL_set_fd(peer.m_ssl.get(), fd) != 1) {
        throw std::runtime_error("attach reference SSL to socket");
    }
    return peer;
}

ReferencePeer::ReferencePeer(SSL_CTX* ctx, const char* host)
    : m_ssl(SSL_new(ctx), SSL_free) {
    if(!m_ssl) throw std::runtime_error("create reference SSL");
    if(host) {
        SSL_set_connect_state(m_ssl.get());
        if(SSL_set1_host(m_ssl.get(), host) != 1
           || SSL_set_tlsext_host_name(m_ssl.get(), host) != 1) {
            throw std::runtime_error("set reference client hostname");
        }
    } else {
        SSL_set_accept_state(m_ssl.get());
    }
}

PeerStep ReferencePeer::finish(int ret, size_t bytes) const {
    const int error = ret == 1 ? SSL_ERROR_NONE : SSL_get_error(m_ssl.get(), ret);
    const auto code = ERR_peek_last_error();
    ERR_clear_error();
    return {ret, error, bytes, code};
}

PeerStep ReferencePeer::handshake() {
    ERR_clear_error();
    return finish(SSL_do_handshake(m_ssl.get()));
}

PeerStep ReferencePeer::read(void* buf, size_t len) {
    ERR_clear_error();
    size_t bytes = 0;
    const int ret = SSL_read_ex(m_ssl.get(), buf, len, &bytes);
    return finish(ret, bytes);
}

PeerStep ReferencePeer::write(const void* buf, size_t len) {
    ERR_clear_error();
    size_t bytes = 0;
    const int ret = SSL_write_ex(m_ssl.get(), buf, len, &bytes);
    return finish(ret, bytes);
}

PeerStep ReferencePeer::shutdown() {
    ERR_clear_error();
    const int ret = SSL_shutdown(m_ssl.get());
    return ret == 0 ? PeerStep{} : finish(ret);
}

size_t ReferencePeer::takeOutput(void* buf, size_t len) {
    if(!m_wire) throw std::logic_error("socket reference peer owns no wire BIO");
    if(len == 0) return 0;
    size_t bytes = 0;
    if(BIO_read_ex(m_wire.get(), buf, len, &bytes) != 1 && !BIO_should_retry(m_wire.get())
       && !BIO_eof(m_wire.get())) {
        throw std::runtime_error("read reference wire BIO");
    }
    return bytes;
}

size_t ReferencePeer::putInput(const void* buf, size_t len) {
    if(!m_wire) throw std::logic_error("socket reference peer owns no wire BIO");
    if(len == 0) return 0;
    size_t bytes = 0;
    if(BIO_write_ex(m_wire.get(), buf, len, &bytes) != 1 && !BIO_should_retry(m_wire.get())) {
        throw std::runtime_error("write reference wire BIO");
    }
    return bytes;
}

void ReferencePeer::inputEof() {
    if(!m_wire || BIO_shutdown_wr(m_wire.get()) != 1) {
        throw std::runtime_error("close reference wire input");
    }
}

size_t ReferencePeer::pendingOutput() const {
    if(!m_wire) return 0;
    return BIO_ctrl_pending(m_wire.get());
}

size_t ReferencePeer::inputSpace() const {
    if(!m_wire) return 0;
    return BIO_ctrl_get_write_guarantee(m_wire.get());
}

}
