#pragma once

#include "tls_stream.h"
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

namespace bronx::gateway {

enum class TlsDir { IN, OUT };

class TlsState : public std::enable_shared_from_this<TlsState> {
public:
    BxTlsStream::ptr open(TlsDir dir, const BxSocket::ptr& sock, const BxTlsConfig::ptr& cfg,
                          const TlsPeer& peer, size_t limit, BxTlsStream::TimePoint due);
    void poolHit();
    void reload(bool ok);
    BxSocket::ptr trackUpstream(BxSocket::ptr sock);
    void closeUpstreams();
    std::string metrics() const;

private:
    struct Counters {
        std::atomic<size_t> pending{0}, active{0};
        std::atomic<uint64_t> accepted{0}, rejected{0}, micros{0};
        std::atomic<uint64_t> tls12{0}, tls13{0}, offered{0}, resumed{0}, fallback{0};
        std::atomic<uint64_t> alpn{0};
        std::array<std::atomic<uint64_t>, size_t(TlsWhy::Resource) + 1> handshakeErrors{};
        std::array<std::atomic<uint64_t>, size_t(TlsWhy::Resource) + 1> ioErrors{};
        std::atomic<uint64_t> waits{0}, shortWrites{0};
    };
    struct Connection;
    struct Socket;
    std::array<Counters, 2> m_dir;
    std::atomic<uint64_t> m_poolHits{0}, m_reloadOk{0}, m_reloadFail{0};
    std::mutex m_socketsMutex;
    std::unordered_map<const BxSocket*, BxSocket::weak_ptr> m_sockets;
    bool m_stopping = false;
};

}
