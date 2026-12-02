#pragma once

#include "tls_config.h"
#include "tls_stream.h"
#include <list>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <openssl/ssl.h>

namespace bronx{

using TlsCtx = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using TlsSession = std::shared_ptr<SSL_SESSION>;
using TlsClock = std::chrono::steady_clock;

struct TlsSessionEntry{
    TlsSession session;
    TlsClock::time_point due;
    time_t validUntil = 0;
    size_t bytes = 0;
};

class TlsSessions{
public:
    explicit TlsSessions(const TlsClientConfig& config);
    TlsSessionEntry take(const std::string& key);
    void put(const std::string& key, TlsSession session, time_t validUntil);
    void retire();

private:
    using Entries = std::list<std::pair<std::string, TlsSessionEntry>>;
    void remove(Entries::iterator entry, Entries& removed);

    std::mutex mutex_;
    Entries entries_;
    std::unordered_multimap<std::string, Entries::iterator> index_;
    size_t bytes_ = 0;
    size_t perPeer_;
    size_t limit_;
    size_t maxBytes_;
    std::chrono::seconds timeout_;
    bool retired_ = false;
};

struct TlsTicket{
    ~TlsTicket();
    std::array<unsigned char, 16> name{};
    std::array<unsigned char, 32> cipher{};
    std::array<unsigned char, 32> auth{};
};

struct TlsTickets{
    TlsTicket current;
    std::shared_ptr<const TlsTicket> previous;
    TlsClock::time_point previousDue{};
};

using TlsTicketKeys = std::atomic<std::shared_ptr<const std::vector<TlsTickets>>>;

struct TlsServerSite{
    TlsCtx ctx{nullptr, SSL_CTX_free};
    std::array<unsigned char, SSL_MAX_SID_CTX_LENGTH> id{};
};

struct TlsConnection{
    TlsSessions* cache = nullptr;
    std::string sessionKey;
    TlsSessionEntry candidate;
    std::array<TlsSession, 2> sessions{};
    size_t count = 0;
    time_t validUntil = 0;
    bool confirmed = false;
    size_t site = 0;
    const TlsTicketKeys* tickets = nullptr;
};

struct BxTlsConfig::Impl{
    TlsCtx ctx{nullptr, SSL_CTX_free};
    TlsPolicy policy;
    std::vector<TlsServerSite> sites;
    std::unordered_map<std::string, size_t> exact;
    std::unordered_map<std::string, size_t> wildcard;
    std::unique_ptr<TlsSessions> cache;
    std::mutex mutex;
    bool retired = false;
    TlsTicketKeys tickets;

    static int clientHello(SSL* ssl, int* alert, void* data) noexcept;
    static int servername(SSL* ssl, int* alert, void* data) noexcept;
    static int alpn(SSL* ssl, const unsigned char** out, unsigned char* len,
                    const unsigned char* in, unsigned int size, void* data) noexcept;
    static int ticket(SSL* ssl, unsigned char* name, unsigned char* iv,
                      EVP_CIPHER_CTX* cipher, EVP_MAC_CTX* auth, int encrypt) noexcept;
};

bool NormalizeTlsName(std::string_view name, std::string& out);
bool SetTlsPeer(SSL* ssl, const TlsPeer& peer, TlsConnection& conn);
void SaveTlsErrors(TlsError& error);
int NewTlsSession(SSL* ssl, SSL_SESSION* session) noexcept;
void ConfirmTlsSession(SSL* ssl, TlsConnection& conn);

// Keep the scripted transport at the same boundary as nonblocking socket I/O.
class TlsIo{
public:
    struct Result{
        int count;
        int error = 0;
    };

    virtual ~TlsIo() = default;
    virtual Result read(void* buf, size_t len) = 0;
    virtual Result write(const void* buf, size_t len) = 0;
    virtual int wait(bool write, BxTlsStream::TimePoint due) = 0;
    virtual int stopped() const = 0;
    virtual int64_t timeout(bool write) const = 0;
    virtual void close() = 0;

    static BxTlsStream::ptr MakeStream(std::unique_ptr<TlsIo> io, std::unique_ptr<BxTls> tls,
                                      std::chrono::milliseconds timeout);
};

}
