#pragma once

#include <cstddef>
#include <memory>
#include <openssl/ssl.h>

namespace bronx_test {

struct PeerStep {
    int ret = 0;
    int error = SSL_ERROR_NONE;
    size_t bytes = 0;
    unsigned long code = 0;

    bool done() const { return ret == 1; }
    bool wantsIo() const { return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE; }
};

class ReferencePeer {
public:
    ReferencePeer(SSL_CTX* ctx, size_t cap, const char* host = nullptr);
    static ReferencePeer onSocket(SSL_CTX* ctx, int fd, const char* host = nullptr);

    PeerStep handshake();
    PeerStep read(void* buf, size_t len);
    PeerStep write(const void* buf, size_t len);
    PeerStep shutdown();

    size_t takeOutput(void* buf, size_t len);
    size_t putInput(const void* buf, size_t len);
    void inputEof();
    size_t pendingOutput() const;
    size_t inputSpace() const;
    long verifyResult() const { return SSL_get_verify_result(m_ssl.get()); }
    int version() const { return SSL_version(m_ssl.get()); }
    SSL* ssl() const { return m_ssl.get(); }

private:
    ReferencePeer(SSL_CTX* ctx, const char* host);
    PeerStep finish(int ret, size_t bytes = 0) const;

    std::unique_ptr<SSL, decltype(&SSL_free)> m_ssl{nullptr, SSL_free};
    std::unique_ptr<BIO, decltype(&BIO_free)> m_wire{nullptr, BIO_free};
};

}
