#pragma once

#include "tls.h"
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace bronx{

struct TlsPolicy{
    TlsVersion minVersion = TlsVersion::V12;
    TlsVersion maxVersion = TlsVersion::V13;
    bool allowNoAlpn = false;
    std::chrono::milliseconds ioTimeout{30000};
    std::chrono::seconds sessionTimeout{3600};
};

struct TlsSite{
    std::string chain;
    std::string key;
    std::vector<std::string> names;
};

struct TlsServerConfig{
    TlsPolicy policy;
    TlsSite fallback;
    std::vector<TlsSite> sites;
    size_t sessionIds = 1024;
    unsigned int tickets = 2;
};

struct TlsClientConfig{
    TlsPolicy policy;
    std::string ca;
    size_t sessionsPerPeer = 2;
    size_t sessions = 1024;
    size_t sessionBytes = 4 * 1024 * 1024;
};

struct TlsPeer{
    std::string endpoint;
    uint16_t port = 0;
    std::string name;
    std::string sni;
};

class BxTlsConfig{
public:
    using ptr = std::shared_ptr<const BxTlsConfig>;

    static bool Init(TlsError& error);
    static ptr Server(const TlsServerConfig& config, TlsError& error);
    static ptr Client(const TlsClientConfig& config, TlsError& error);
    ~BxTlsConfig();

    std::chrono::milliseconds ioTimeout() const;
    bool validPeer(const TlsPeer& peer) const;

    // Called by the owner of the active configuration generation.
    bool rotateTickets(TlsError& error) const;
    void retire() const;

private:
    friend class BxTls;
    struct Impl;
    explicit BxTlsConfig(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}
