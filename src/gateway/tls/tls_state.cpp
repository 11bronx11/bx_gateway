#include "tls_state.h"
#include "fiber.h"
#include "log.h"
#include <cerrno>
#include <sstream>

namespace bronx::gateway {

static auto g_logger = BRONX_LOG_NAME("system");

struct TlsState::Connection {
    std::shared_ptr<TlsState> state;
    Counters* counts;
    BxTlsStream::ptr tls;

    ~Connection() {
        auto error = tls->error();
        if(error.why != TlsWhy::None) ++counts->ioErrors[size_t(error.why)];
        auto stats = tls->stats();
        counts->waits += stats.waits;
        counts->shortWrites += stats.shortWrites;
        --counts->active;
    }
};

BxTlsStream::ptr TlsState::open(TlsDir dir, const BxSocket::ptr& sock,
                                const BxTlsConfig::ptr& cfg, const TlsPeer& peer,
                                size_t limit, BxTlsStream::TimePoint due) {
    auto& counts = m_dir[size_t(dir)];
    size_t pending = counts.pending.load();
    do {
        if(pending >= limit) {
            ++counts.rejected;
            sock->close();
            SetFiberErrno(EBUSY);
            return {};
        }
    } while(!counts.pending.compare_exchange_weak(pending, pending + 1));
    struct Hold {
        std::atomic<size_t>& pending;
        ~Hold() { --pending; }
    } hold{counts.pending};

    const auto begin = std::chrono::steady_clock::now();
    TlsError error;
    auto tls = BxTlsStream::Create(sock, cfg, peer, error);
    if(!tls || !tls->handshake(due)) {
        if(tls) error = tls->error();
        ++counts.handshakeErrors[size_t(error.why)];
        BRONX_LOG_DEBUG(g_logger) << "TLS handshake direction=" << size_t(dir)
            << " stage=" << int(error.stage) << " reason=" << int(error.why)
            << " verify=" << error.verify << " system=" << error.sysError;
        sock->close();
        int err = error.sysError;
        if(!err) err = error.why == TlsWhy::Resource ? ENOMEM : EPROTO;
        SetFiberErrno(err);
        return {};
    }
    const auto info = tls->info();
    auto connection = std::make_shared<Connection>();
    connection->state = shared_from_this();
    connection->counts = &counts;
    connection->tls = tls;
    ++counts.active;
    ++counts.accepted;
    if(info.http11) ++counts.alpn;
    counts.micros += std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - begin).count();
    ++(info.version == TlsVersion::V12 ? counts.tls12 : counts.tls13);
    if(info.sessionOffered) ++counts.offered;
    if(info.sessionReused) ++counts.resumed;
    if(info.sessionOffered && !info.sessionReused) ++counts.fallback;
    return BxTlsStream::ptr(std::move(connection), tls.get());
}

void TlsState::poolHit() { ++m_poolHits; }
void TlsState::reload(bool ok) { ++(ok ? m_reloadOk : m_reloadFail); }

struct TlsState::Socket {
    std::shared_ptr<TlsState> state;
    BxSocket::ptr sock;

    ~Socket() {
        if(!state) return;
        std::lock_guard lock(state->m_socketsMutex);
        state->m_sockets.erase(sock.get());
    }
};

BxSocket::ptr TlsState::trackUpstream(BxSocket::ptr sock) {
    auto owner = std::make_shared<Socket>();
    owner->sock = std::move(sock);
    auto* socket = owner->sock.get();
    {
        std::lock_guard lock(m_socketsMutex);
        if(m_stopping) {
            SetFiberErrno(ECANCELED);
            return {};
        }
        m_sockets.emplace(socket, owner->sock);
        owner->state = shared_from_this();
    }
    return BxSocket::ptr(std::move(owner), socket);
}

void TlsState::closeUpstreams() {
    decltype(m_sockets) old;
    {
        std::lock_guard lock(m_socketsMutex);
        m_stopping = true;
        old.swap(m_sockets);
    }
    for(auto& [address, weak] : old) {
        if(auto sock = weak.lock()) sock->close();
    }
}

std::string TlsState::metrics() const {
    std::ostringstream out;
    constexpr const char* reasons[] = {
        "none", "verify", "protocol", "truncated", "io", "timeout", "cancelled", "resource"
    };
    for(size_t i = 0; i < m_dir.size(); ++i) {
        const auto dir = i == 0 ? "in" : "out";
        const auto& c = m_dir[i];
        auto gauge = [&](const char* name, uint64_t value) {
            out << "gateway_tls_" << name << "{direction=\"" << dir << "\"} " << value << '\n';
        };
        gauge("active", c.active);
        gauge("handshaking", c.pending);
        gauge("handshake_ok_total", c.accepted);
        gauge("handshake_rejected_total", c.rejected);
        gauge("handshake_microseconds_total", c.micros);
        gauge("session_offered_total", c.offered);
        gauge("session_resumed_total", c.resumed);
        gauge("session_fallback_total", c.fallback);
        gauge("alpn_http11_total", c.alpn);
        gauge("io_wait_total", c.waits);
        gauge("io_short_write_total", c.shortWrites);
        out << "gateway_tls_version_total{direction=\"" << dir << "\",version=\"1.2\"} " << c.tls12 << '\n';
        out << "gateway_tls_version_total{direction=\"" << dir << "\",version=\"1.3\"} " << c.tls13 << '\n';
        for(size_t j = 1; j < std::size(reasons); ++j) {
            out << "gateway_tls_handshake_errors_total{direction=\"" << dir << "\",reason=\""
                << reasons[j] << "\"} " << c.handshakeErrors[j] << '\n';
            out << "gateway_tls_io_errors_total{direction=\"" << dir << "\",reason=\""
                << reasons[j] << "\"} " << c.ioErrors[j] << '\n';
        }
    }
    out << "gateway_tls_pool_hits_total " << m_poolHits << '\n';
    const auto generation = m_reloadOk.load();
    out << "gateway_tls_generation " << generation << '\n';
    out << "gateway_tls_reload_total{result=\"ok\"} " << generation << '\n';
    out << "gateway_tls_reload_total{result=\"fail\"} " << m_reloadFail << '\n';
    return out.str();
}

}
