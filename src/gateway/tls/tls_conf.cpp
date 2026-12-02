#include "tls_conf.h"
#include "log.h"
#include <stdexcept>
#include <yaml-cpp/yaml.h>

namespace bronx::gateway {
namespace {

template<class T>
T read(const YAML::Node& node, const char* key, T fallback) {
    return node[key] ? node[key].as<T>() : fallback;
}

uint32_t limit(const YAML::Node& node, const char* key, uint32_t fallback, uint32_t max) {
    auto n = read<int64_t>(node, key, fallback);
    if(n <= 0 || n > max) throw std::invalid_argument(std::string("invalid TLS ") + key);
    return uint32_t(n);
}

TlsVersion version(const std::string& value) {
    if(value == "1.2") return TlsVersion::V12;
    if(value == "1.3") return TlsVersion::V13;
    throw std::invalid_argument("invalid TLS version");
}

TlsPolicy policy(const YAML::Node& node) {
    TlsPolicy p;
    p.minVersion = version(read<std::string>(node, "min_version", "1.2"));
    p.maxVersion = version(read<std::string>(node, "max_version", "1.3"));
    p.allowNoAlpn = read(node, "allow_no_alpn", false);
    p.ioTimeout = std::chrono::milliseconds(limit(node, "io_ms", 30000, 86400000));
    p.sessionTimeout = std::chrono::seconds(limit(node, "session_seconds", 3600, 604800));
    return p;
}

TlsSite site(const YAML::Node& node) {
    return {node["chain"].as<std::string>(), node["key"].as<std::string>(),
            read(node, "names", std::vector<std::string>{})};
}

}

TlsConfig::ptr LoadTlsConfig(const YAML::Node& root) {
    auto out = std::make_shared<TlsConfig>();
    auto config = root["tls"];
    std::unordered_map<std::string, BxTlsConfig::ptr> servers;
    if(config) {
        if(!config.IsMap()) throw std::invalid_argument("tls must be a map");
        out->inboundLimit = limit(config, "inbound_limit", 128, 65536);
        out->outboundLimit = limit(config, "outbound_limit", 128, 65536);
        out->handshake = std::chrono::milliseconds(limit(config, "handshake_ms", 5000, 60000));
        out->shutdown = std::chrono::milliseconds(limit(config, "shutdown_ms", 500, 30000));
        if(auto list = config["servers"]) {
            if(!list.IsMap()) throw std::invalid_argument("tls.servers must be a map");
            for(const auto& item : list) {
                auto name = item.first.as<std::string>();
                auto node = item.second;
                TlsServerConfig input;
                input.policy = policy(node);
                input.fallback = site(node["default"]);
                if(auto sites = node["sites"]) {
                    if(!sites.IsSequence()) throw std::invalid_argument("tls server sites must be a sequence");
                    for(const auto& entry : sites) input.sites.push_back(site(entry));
                }
                input.sessionIds = read(node, "session_ids", input.sessionIds);
                input.tickets = read(node, "tickets", input.tickets);
                TlsError error;
                auto profile = BxTlsConfig::Server(input, error);
                if(!profile || name.empty() || !servers.emplace(name, profile).second)
                    throw std::invalid_argument("invalid TLS server profile " + name);
                if(input.tickets) {
                    auto rotate = std::chrono::seconds(limit(node, "ticket_rotate_seconds",
                        uint32_t(input.policy.sessionTimeout.count()), uint32_t(input.policy.sessionTimeout.count())));
                    out->servers.emplace_back(std::move(profile), rotate);
                }
            }
        }
        if(auto list = config["clients"]) {
            if(!list.IsMap()) throw std::invalid_argument("tls.clients must be a map");
            for(const auto& item : list) {
                auto name = item.first.as<std::string>();
                auto node = item.second;
                TlsClientConfig input;
                input.policy = policy(node);
                input.ca = node["ca"].as<std::string>();
                input.sessions = read(node, "sessions", input.sessions);
                input.sessionsPerPeer = read(node, "sessions_per_peer", input.sessionsPerPeer);
                input.sessionBytes = read(node, "session_bytes", input.sessionBytes);
                TlsError error;
                auto profile = BxTlsConfig::Client(input, error);
                if(!profile || name.empty() || !out->clients.emplace(name, std::move(profile)).second)
                    throw std::invalid_argument("invalid TLS client profile " + name);
            }
        }
    }
    if(auto server = root["server"]; server && server["tls_profile"]) {
        auto name = server["tls_profile"].as<std::string>();
        auto it = servers.find(name);
        if(it == servers.end()) throw std::invalid_argument("unknown listener TLS profile " + name);
        out->listener = it->second;
    }
    return out;
}

TlsEndpoint LoadTlsEndpoint(const YAML::Node& node, const TlsConfig& cfg,
                            const std::string& group, const std::string& host, uint32_t port) {
    TlsEndpoint out;
    if(!node["tls_profile"]) {
        if(node["tls_name"] || node["tls_sni"]) throw std::invalid_argument("endpoint TLS profile required");
        return out;
    }
    auto name = node["tls_profile"].as<std::string>();
    auto it = cfg.clients.find(name);
    if(it == cfg.clients.end() || !port || port > 65535)
        throw std::invalid_argument("invalid endpoint TLS profile " + name);
    out.profile = it->second;
    out.peer = {group + "/" + host, uint16_t(port),
                read(node, "tls_name", host), read(node, "tls_sni", std::string{})};
    if(!out.profile->validPeer(out.peer)) throw std::invalid_argument("invalid endpoint TLS identity");
    out.limit = cfg.outboundLimit;
    out.timeout = cfg.handshake;
    out.shutdown = cfg.shutdown;
    return out;
}

void TlsConfig::prepare(BxTimerManager& timers, const std::shared_ptr<std::atomic<bool>>& active) {
    for(const auto& [profile, interval] : servers) {
        m_timers.push_back(timers.addTimer(std::chrono::duration_cast<std::chrono::milliseconds>(interval).count(),
            [profile, active] {
                if(!active->load()) return;
                TlsError error;
                if(!profile->rotateTickets(error)) {
                    BRONX_LOG_WARN(BRONX_LOG_NAME("system")) << "TLS ticket rotation failed";
                }
            }, true));
    }
}

void TlsConfig::retire() {
    for(auto& timer : m_timers) timer->cancel();
    m_timers.clear();
    for(const auto& [profile, interval] : servers) profile->retire();
    for(const auto& [name, profile] : clients) profile->retire();
}

}
