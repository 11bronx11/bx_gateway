#pragma once

#include <cstdint>
#include <memory>
#include <openssl/ssl.h>
#include <utility>

namespace bronx_test {

class TlsFixture {
public:
    static constexpr const char* host = "tls.test";

    enum class Cert { Valid, Expired, Future, CommonNameOnly, ClientOnly };

    explicit TlsFixture(int version, Cert cert = Cert::Valid);
    SSL_CTX* client() const { return m_client.get(); }
    SSL_CTX* server() const { return m_server.get(); }

private:
    using Ctx = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    Ctx m_client{nullptr, SSL_CTX_free};
    Ctx m_server{nullptr, SSL_CTX_free};
};

class TestFd {
public:
    explicit TestFd(int fd);
    ~TestFd();
    TestFd(TestFd&& other) noexcept;
    TestFd(const TestFd&) = delete;
    TestFd& operator=(const TestFd&) = delete;

    int get() const { return m_fd; }

private:
    int m_fd;
};

class Loopback {
public:
    Loopback();
    std::pair<TestFd, TestFd> connect() const;

private:
    TestFd m_listener;
    uint16_t m_port;
};

}
