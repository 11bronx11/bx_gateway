#include "tls_fixture.h"

#include <cerrno>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>

namespace bronx_test {
namespace {

using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
using Extension = std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)>;

void check(bool ok, const char* where) {
    if(ok) return;
    char error[256]{};
    if(const auto code = ERR_peek_last_error()) {
        ERR_error_string_n(code, error, sizeof(error));
    }
    ERR_clear_error();
    throw std::runtime_error(std::string(where) + " " + error);
}

Key make_key() {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>
        ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
    check(ctx && EVP_PKEY_keygen_init(ctx.get()) == 1
          && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx.get(), NID_X9_62_prime256v1) == 1,
          "configure fixture EC key");
    EVP_PKEY* key = nullptr;
    const int ret = EVP_PKEY_keygen(ctx.get(), &key);
    Key owned(key, EVP_PKEY_free);
    check(ret == 1, "generate fixture EC key");
    return owned;
}

void add_ext(X509* cert, X509V3_CTX& ctx, int nid, const char* value) {
    Extension ext(X509V3_EXT_conf_nid(nullptr, &ctx, nid, value), X509_EXTENSION_free);
    check(ext && X509_add_ext(cert, ext.get(), -1) == 1, "X509_add_ext");
}

Cert make_cert(EVP_PKEY* key, X509* ca, EVP_PKEY* issuer,
               TlsFixture::Cert kind = TlsFixture::Cert::Valid) {
    using Kind = TlsFixture::Cert;
    const char* name = ca ? TlsFixture::host : "Bronx TLS Test CA";
    Cert cert(X509_new(), X509_free);
    check(bool(cert), "X509_new");
    check(X509_set_version(cert.get(), 2) == 1, "X509_set_version");
    check(ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), ca ? 2 : 1) == 1,
          "ASN1_INTEGER_set");
    const long since = kind == Kind::Future ? 86400 : -172800;
    const long until = kind == Kind::Expired ? -86400 : (kind == Kind::Future ? 172800 : 86400);
    check(X509_gmtime_adj(X509_getm_notBefore(cert.get()), since) != nullptr, "X509 notBefore");
    check(X509_gmtime_adj(X509_getm_notAfter(cert.get()), until) != nullptr, "X509 notAfter");
    check(X509_set_pubkey(cert.get(), key) == 1, "X509_set_pubkey");
    auto* subject = X509_get_subject_name(cert.get());
    check(X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                                    reinterpret_cast<const unsigned char*>(name),
                                    -1, -1, 0) == 1,
          "X509_NAME_add_entry_by_txt");
    auto* signer = ca ? ca : cert.get();
    check(X509_set_issuer_name(cert.get(), X509_get_subject_name(signer)) == 1,
          "X509_set_issuer_name");

    X509V3_CTX ctx{};
    X509V3_set_ctx(&ctx, signer, cert.get(), nullptr, nullptr, 0);
    add_ext(cert.get(), ctx, NID_basic_constraints, ca ? "critical,CA:FALSE" : "critical,CA:TRUE");
    add_ext(cert.get(), ctx, NID_key_usage, ca ? "critical,digitalSignature" : "critical,keyCertSign");
    if(ca) {
        add_ext(cert.get(), ctx, NID_ext_key_usage, kind == Kind::ClientOnly ? "clientAuth" : "serverAuth");
        if(kind != Kind::CommonNameOnly) {
            const auto san = std::string("DNS:") + name + ",IP:127.0.0.1";
            add_ext(cert.get(), ctx, NID_subject_alt_name, san.c_str());
        }
    }
    check(X509_sign(cert.get(), issuer, EVP_sha256()) > 0, "X509_sign");
    return cert;
}

}

TlsFixture::TlsFixture(int version, Cert kind)
    : m_client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free)
    , m_server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free) {
    check(m_client && m_server, "SSL_CTX_new");
    for(auto* ctx : {m_client.get(), m_server.get()}) {
        check(SSL_CTX_set_min_proto_version(ctx, version) == 1
              && SSL_CTX_set_max_proto_version(ctx, version) == 1,
              "SSL_CTX protocol version");
    }

    auto caKey = make_key();
    auto ca = make_cert(caKey.get(), nullptr, caKey.get());
    auto key = make_key();
    auto cert = make_cert(key.get(), ca.get(), caKey.get(), kind);
    check(SSL_CTX_use_certificate(m_server.get(), cert.get()) == 1
          && SSL_CTX_use_PrivateKey(m_server.get(), key.get()) == 1
          && SSL_CTX_check_private_key(m_server.get()) == 1,
          "SSL_CTX server identity");
    check(X509_STORE_add_cert(SSL_CTX_get_cert_store(m_client.get()), ca.get()) == 1,
          "X509_STORE_add_cert");
    SSL_CTX_set_verify(m_client.get(), SSL_VERIFY_PEER, nullptr);
}

TestFd::TestFd(int fd) : m_fd(fd) {
    if(fd < 0) throw std::system_error(errno, std::generic_category(), "create test socket");
}

TestFd::~TestFd() {
    if(m_fd >= 0) ::close(m_fd);
}

TestFd::TestFd(TestFd&& other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {
}

Loopback::Loopback()
    : m_listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if(::bind(m_listener.get(), reinterpret_cast<sockaddr*>(&addr), len) != 0
       || ::listen(m_listener.get(), 8) != 0
       || ::getsockname(m_listener.get(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        throw std::system_error(errno, std::generic_category(), "listen on loopback");
    }
    m_port = addr.sin_port;
}

std::pair<TestFd, TestFd> Loopback::connect() const {
    TestFd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = m_port;
    if(::connect(client.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if(errno != EINPROGRESS) {
            throw std::system_error(errno, std::generic_category(), "connect loopback");
        }
        pollfd fd{client.get(), POLLOUT, 0};
        const int ready = ::poll(&fd, 1, 1000);
        if(ready <= 0) {
            throw std::system_error(ready == 0 ? ETIMEDOUT : errno, std::generic_category(),
                                    "wait for loopback connect");
        }
        int error = 0;
        socklen_t len = sizeof(error);
        if(::getsockopt(client.get(), SOL_SOCKET, SO_ERROR, &error, &len) != 0 || error != 0) {
            throw std::system_error(error ? error : errno, std::generic_category(),
                                    "finish loopback connect");
        }
    }
    TestFd server(::accept4(m_listener.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
    return {std::move(client), std::move(server)};
}

}
