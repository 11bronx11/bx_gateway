#include "conn_pool.h"
#include "io_hook.h"
#include "fiber.h"
#include <cerrno>
#include <sys/socket.h>

namespace bronx {
namespace gateway {

static bool sock_reusable(const bronx::BxSocket::ptr& sock) {
    if(!sock || !sock->isConnected()) {
        return false;
    }
    char c;
    while(true) {
        ssize_t n = recv_f(sock->getSocket(), &c, 1, MSG_PEEK | MSG_DONTWAIT);
        if(n > 0) {
            return false;       // 有残留字节,复用会串到下一响应。
        }
        if(n == 0) {
            return false;       // 对端已经 FIN。
        }
        if(errno == EINTR) {
            continue;
        }
        if(errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;        // 暂无可读字节,连接仍可尝试复用。
        }
        return false;
    }
}

ConnectionPool::ConnectionPool(BxAddress::ptr addr, const ConnPoolConfig& cfg)
    : ConnectionPool(std::move(addr), cfg, {}, {}) {}

ConnectionPool::ConnectionPool(BxAddress::ptr addr, const ConnPoolConfig& cfg,
                               TlsEndpoint tls, std::shared_ptr<TlsState> state)
    : m_addr(std::move(addr)), m_cfg(cfg), m_tls(std::move(tls)), m_state(std::move(state)) {
    if(m_tls.profile && !m_state) m_state = std::make_shared<TlsState>();
}

BxSocket::ptr ConnectionPool::acquire(uint64_t wait, bool* fromPool) {
    if(m_tls.profile) { SetFiberErrno(EINVAL); return {}; }
    bool reused = false;
    AcqWhy why;
    auto conn = borrow(wait, 0, reused, why);
    if(fromPool) *fromPool = reused;
    return std::move(conn.sock);
}

BxSocket::ptr ConnectionPool::createFresh(uint64_t wait) {
    if(m_tls.profile) { SetFiberErrno(EINVAL); return {}; }
    AcqWhy why;
    return connect(wait, 0, why).sock;
}

void ConnectionPool::release(BxSocket::ptr sock, bool reusable) {
    put({std::move(sock), {}}, reusable);
}

UpstreamConn ConnectionPool::borrow(uint64_t wait, uint64_t due, bool& reused, AcqWhy& why) {
    reused = false;
    why = AcqWhy::NONE;
    while(leftMs(due)) {
        Entry entry;
        {
            std::lock_guard lk(m_mutex);
            if(m_idle.empty()) break;
            entry = std::move(m_idle.front());
            m_idle.pop_front();
        }
        const auto idle = std::chrono::steady_clock::now() - entry.idleSince;
        if(idle >= std::chrono::milliseconds(m_cfg.idleTimeoutMs)) continue;
        auto& conn = entry.conn;
        if(conn.tls ? !conn.tls->checkIdle() : !sock_reusable(conn.sock)) continue;
        {
            std::lock_guard lk(m_mutex);
            if(m_retired) break;
        }
        reused = true;
        if(conn.tls) m_state->poolHit();
        return std::move(conn);
    }
    return connect(wait, due, why);
}

UpstreamConn ConnectionPool::connect(uint64_t wait, uint64_t due, AcqWhy& why) {
    wait = std::min(wait, leftMs(due));
    if(!wait) {
        why = AcqWhy::DEADLINE;
        SetFiberErrno(ETIMEDOUT);
        return {};
    }
    why = AcqWhy::CONNECT;
    if(!m_addr) return {};
    auto sock = BxSocket::MakeTcp(m_addr);
    if(!sock || !sock->connect(m_addr, wait)) {
        if(GetFiberErrno() == ETIMEDOUT) why = AcqWhy::TIMEOUT;
        return {};
    }
    if(m_state) {
        sock = m_state->trackUpstream(std::move(sock));
        if(!sock) {
            why = AcqWhy::BUSY;
            return {};
        }
    }
    BxTlsStream::ptr tls;
    if(m_tls.profile) {
        auto ms = std::min(uint64_t(m_tls.timeout.count()), leftMs(due));
        if(!ms) {
            why = AcqWhy::DEADLINE;
            SetFiberErrno(ETIMEDOUT);
            return {};
        }
        tls = m_state->open(TlsDir::OUT, sock, m_tls.profile, m_tls.peer, m_tls.limit,
                            std::chrono::steady_clock::now() + std::chrono::milliseconds(ms));
        if(!tls) {
            const int err = GetFiberErrno();
            why = err == EBUSY || err == ECANCELED || err == ENOMEM ? AcqWhy::BUSY
                : err == ETIMEDOUT ? AcqWhy::TIMEOUT : AcqWhy::HANDSHAKE;
            return {};
        }
    }
    why = AcqWhy::NONE;
    return {std::move(sock), std::move(tls)};
}

void ConnectionPool::put(UpstreamConn conn, bool reusable) {
    if(!conn || bool(m_tls.profile) != bool(conn.tls) || !reusable) return;
    if(conn.tls ? !conn.tls->checkIdle() : !sock_reusable(conn.sock)) return;

    std::lock_guard lk(m_mutex);
    if(!m_retired && m_idle.size() < m_cfg.maxIdle) {
        m_idle.push_back({std::move(conn), std::chrono::steady_clock::now()});
    }
}

void ConnectionPool::retire() {
    std::deque<Entry> old;
    {
        std::lock_guard lk(m_mutex);
        m_retired = true;
        old.swap(m_idle);
    }
}

size_t ConnectionPool::idleCount() const {
    std::lock_guard lk(m_mutex);
    return m_idle.size();
}

} // namespace gateway
} // namespace bronx
