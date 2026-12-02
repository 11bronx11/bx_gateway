#pragma once

#include "tls_fixture.h"
#include "tls_stream.h"

#include <filesystem>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <stdexcept>
#include <unistd.h>

namespace bronx_test{

inline void check(bool ok, const char* what){
    if(!ok) throw std::runtime_error(what);
}

inline void check_tls(bool ok, bronx::TlsError error, const char* what){
    if(ok) return;
    char reason[256]{};
    if(error.ncode) ERR_error_string_n(error.codes[0], reason, sizeof(reason));
    throw std::runtime_error(std::string(what) + " stage=" + std::to_string(int(error.stage))
        + " why=" + std::to_string(int(error.why)) + " sys=" + std::to_string(error.sysError)
        + " verify=" + std::to_string(error.verify) + " " + reason);
}

class TestPem{
public:
    explicit TestPem(const TlsFixture& fixture){
        char path[] = "/tmp/bronx_tls_XXXXXX";
        check(mkdtemp(path) != nullptr, "create TLS test directory");
        m_dir = path;
        try{
            auto write = [&](const char* name, auto fn){
                std::unique_ptr<BIO, decltype(&BIO_free)> file(
                    BIO_new_file((m_dir / name).c_str(), "w"), BIO_free);
                check(file && fn(file.get()) == 1, "write TLS test PEM");
            };
            auto* ca = X509_STORE_get0_objects(SSL_CTX_get_cert_store(fixture.client()));
            write("ca.pem", [&](BIO* out){
                return PEM_write_bio_X509(out, X509_OBJECT_get0_X509(sk_X509_OBJECT_value(ca, 0)));
            });
            write("cert.pem", [&](BIO* out){
                return PEM_write_bio_X509(out, SSL_CTX_get0_certificate(fixture.server()));
            });
            write("key.pem", [&](BIO* out){
                return PEM_write_bio_PrivateKey(out, SSL_CTX_get0_privatekey(fixture.server()),
                                               nullptr, nullptr, 0, nullptr, nullptr);
            });
        } catch(...){
            cleanup();
            throw;
        }
    }

    ~TestPem(){ cleanup(); }
    TestPem(const TestPem&) = delete;

    bronx::TlsServerConfig server(int version) const{
        bronx::TlsServerConfig cfg;
        cfg.policy.minVersion = cfg.policy.maxVersion = tlsVersion(version);
        cfg.fallback = {(m_dir / "cert.pem").string(), (m_dir / "key.pem").string(), {}};
        auto site = cfg.fallback;
        site.names = {TlsFixture::host, "*.example.test"};
        cfg.sites.push_back(std::move(site));
        return cfg;
    }

    bronx::TlsClientConfig client(int version) const{
        bronx::TlsClientConfig cfg;
        cfg.policy.minVersion = cfg.policy.maxVersion = tlsVersion(version);
        cfg.ca = (m_dir / "ca.pem").string();
        return cfg;
    }

    static bronx::TlsVersion tlsVersion(int version){
        return version == TLS1_2_VERSION ? bronx::TlsVersion::V12 : bronx::TlsVersion::V13;
    }

private:
    void cleanup(){
        std::error_code error;
        std::filesystem::remove_all(m_dir, error);
    }
    std::filesystem::path m_dir;
};

inline bronx::BxTlsConfig::ptr server_config(const bronx::TlsServerConfig& cfg){
    bronx::TlsError error;
    auto config = bronx::BxTlsConfig::Server(cfg, error);
    check_tls(bool(config), error, "build server profile");
    return config;
}

inline bronx::BxTlsConfig::ptr client_config(const bronx::TlsClientConfig& cfg){
    bronx::TlsError error;
    auto config = bronx::BxTlsConfig::Client(cfg, error);
    check_tls(bool(config), error, "build client profile");
    return config;
}

inline bronx::TlsPeer test_peer(){
    return {"backend", 443, TlsFixture::host, {}};
}

inline std::unique_ptr<bronx::BxTls> engine(const bronx::BxTlsConfig::ptr& cfg,
                                           const bronx::TlsPeer& peer, size_t cap){
    bronx::TlsError error;
    auto result = bronx::BxTls::Create(cfg, peer, error, cap);
    check_tls(bool(result), error, "create TLS engine");
    return result;
}

inline bronx::BxTlsStream::ptr stream(bronx::BxSocket::ptr sock,
                                     const bronx::BxTlsConfig::ptr& cfg,
                                     const bronx::TlsPeer& peer = {}){
    bronx::TlsError error;
    auto result = bronx::BxTlsStream::Create(std::move(sock), cfg, peer, error);
    check_tls(bool(result), error, "create TLS stream");
    return result;
}

}
