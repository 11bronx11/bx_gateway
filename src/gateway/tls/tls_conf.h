#pragma once

#include "tls_config.h"
#include "timer.h"
#include <atomic>
#include <unordered_map>

namespace YAML { class Node; }
namespace bronx::gateway {

struct TlsEndpoint {
    BxTlsConfig::ptr profile;
    TlsPeer peer;
    size_t limit = 128;
    std::chrono::milliseconds timeout{5000};
    std::chrono::milliseconds shutdown{500};
};

struct TlsConfig {
    using ptr = std::shared_ptr<TlsConfig>;

    BxTlsConfig::ptr listener;
    size_t inboundLimit = 128;
    size_t outboundLimit = 128;
    std::chrono::milliseconds handshake{5000};
    std::chrono::milliseconds shutdown{500};
    std::unordered_map<std::string, BxTlsConfig::ptr> clients;
    std::vector<std::pair<BxTlsConfig::ptr, std::chrono::seconds>> servers;
    bool hasUpstreams = false;

    void prepare(BxTimerManager& timers, const std::shared_ptr<std::atomic<bool>>& active);
    void retire();

private:
    std::vector<BxTimer::ptr> m_timers;
};

TlsConfig::ptr LoadTlsConfig(const YAML::Node& root);
TlsEndpoint LoadTlsEndpoint(const YAML::Node& node, const TlsConfig& cfg,
                            const std::string& group, const std::string& host, uint32_t port);

}
