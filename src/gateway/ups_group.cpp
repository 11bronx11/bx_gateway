#include "ups_group.h"
#include "endpoint.h"
#include "net_socket.h"
#include "str.h"
#include "http_parse.h"
#include "util.h"
#include "io.h"
#include <algorithm>
#include <cerrno>
#include <mutex>
#include <sstream>
#include <cstdlib>
#include <limits>
#include <optional>
#include <unistd.h>

namespace bronx {
namespace gateway {

// WeightedRr
size_t WeightedRr::select(const std::vector<LbCand>& c) {
    if(c.empty()) return SIZE_MAX;
    std::lock_guard lk(m_mutex);
    bool changed = m_cur.size() != c.size()
                || m_indexes.size() != c.size()
                || m_weights.size() != c.size();
    if(!changed) {
        for(size_t i = 0; i < c.size(); ++i) {
            if(m_indexes[i] != c[i].index || m_weights[i] != c[i].weight) {
                changed = true;
                break;
            }
        }
    }
    if(changed) {
        m_cur.assign(c.size(), 0);
        m_indexes.resize(c.size());
        m_weights.resize(c.size());
        for(size_t i = 0; i < c.size(); ++i) {
            m_indexes[i] = c[i].index;
            m_weights[i] = c[i].weight;
        }
        m_zero_wt_cnt = 0;
    }
    int64_t total = 0;
    for(size_t i = 0; i < c.size(); ++i) {
        m_cur[i] += (int64_t)c[i].weight;
        total += (int64_t)c[i].weight;
    }
    if(total <= 0) {
        return c[m_zero_wt_cnt++ % c.size()].index;
    }
    size_t best = 0;
    for(size_t i = 1; i < c.size(); ++i)
        if(m_cur[i] > m_cur[best]) best = i;
    m_cur[best] -= total;
    return c[best].index;
}

bool IsSupportedLoadBalancer(const std::string& type) {
    return type == "round_robin" || type == "weighted" || type == "least_conn"
        || type == "weighted_least_conn";
}

LoadBalancer::ptr MakeLoadBalancer(const std::string& type) {
    if(type == "weighted") return std::make_shared<WeightedRr>();
    if(type == "least_conn") return std::make_shared<LeastConn>();
    if(type == "weighted_least_conn") return std::make_shared<WeightLeast>();
    return std::make_shared<RrLb>();
}

// Endpoint
Endpoint::Endpoint(const std::string& h, uint32_t p, uint32_t w,
                   const CircuitBreakerConfig& cbCfg, const ConnPoolConfig& poolCfg,
                   uint32_t max, TlsEndpoint tls, std::shared_ptr<TlsState> state, BxIpAddress::ptr addr)
    : host(h), port(p), weight(w)
    , maxInflight(std::min<uint32_t>(max, (uint32_t)std::numeric_limits<int32_t>::max()))
    , cb(std::make_shared<CircuitBreaker>(cbCfg))
{
    if(!addr) {
        addr = bronx::BxAddress::ResolveOneIp(h);
        if(addr) addr->setPort(p);
    }
    pool = std::make_shared<ConnectionPool>(std::move(addr), poolCfg, std::move(tls), std::move(state));
}

bool Endpoint::tryHold() {
    int32_t cur = activeConns.load(std::memory_order_relaxed);
    while(cur >= 0 && cur < std::numeric_limits<int32_t>::max()
            && (maxInflight == 0 || (uint32_t)cur < maxInflight)) {
        if(activeConns.compare_exchange_weak(cur, cur + 1,
                std::memory_order_acq_rel, std::memory_order_relaxed)) return true;
    }
    return false;
}

void Endpoint::dropHold() {
    int32_t cur = activeConns.load(std::memory_order_relaxed);
    while(cur > 0 && !activeConns.compare_exchange_weak(cur, cur - 1,
            std::memory_order_acq_rel, std::memory_order_relaxed)) {}
}

// UpstreamGroup
UpstreamGroup::UpstreamGroup(const std::string& name, LoadBalancer::ptr lb)
    : m_name(name), m_lb(std::move(lb)) {}

void UpstreamGroup::addEndpoint(Endpoint::ptr ep) {
    m_endpoints.push_back(std::move(ep));
}

AcqConn UpstreamGroup::tryAcquire(uint64_t connectTimeoutMs, uint64_t dueMs) {
    if(m_endpoints.empty()) {
        AcqConn out;
        out.why = AcqWhy::DOWN;
        return out;
    }

    std::vector<LbCand> candidates;
    AcqWhy last = AcqWhy::DOWN;
    for(size_t i = 0; i < m_endpoints.size(); ++i) {
        auto& ep = m_endpoints[i];
        if(!ep->healthy.load(std::memory_order_relaxed)) {
            ep->stat.reject(UpWhy::DOWN);
            continue;
        }
        if(!ep->cb->canTry()) {
            ep->stat.reject(UpWhy::OPEN);
            last = AcqWhy::OPEN;
            continue;
        }
        candidates.push_back({i, ep->weight, ep->activeConns.load()});
    }

    while(!candidates.empty()) {
        if(dueMs && leftMs(dueMs) == 0) {
            for(const auto& c : candidates) m_endpoints[c.index]->stat.reject(UpWhy::DEADLINE);
            AcqConn out;
            out.why = last == AcqWhy::TIMEOUT ? AcqWhy::TIMEOUT : AcqWhy::DEADLINE;
            return out;
        }
        size_t idx = m_lb->select(candidates);
        if(idx >= m_endpoints.size()) break;

        auto& ep = m_endpoints[idx];
        if(!ep->healthy.load(std::memory_order_relaxed)) {
            ep->stat.reject(UpWhy::DOWN);
            last = AcqWhy::DOWN;
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [idx](const LbCand& c) { return c.index == idx; }),
                candidates.end());
            continue;
        }
        if(!ep->tryHold()) {
            ep->stat.reject(UpWhy::BUSY);
            last = AcqWhy::BUSY;
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [idx](const LbCand& c) { return c.index == idx; }),
                candidates.end());
            continue;
        }
        uint64_t turn = 0;
        if(!ep->cb->isAllowed(&turn)) {
            ep->dropHold();
            ep->stat.reject(UpWhy::OPEN);
            last = AcqWhy::OPEN;
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [idx](const LbCand& c) { return c.index == idx; }),
                candidates.end());
            continue;
        }
        uint64_t wait = connectTimeoutMs;
        if(dueMs) wait = std::min(wait, leftMs(dueMs));
        if(wait == 0) {
            UpRet ret{UpMark::SKIP, UpWhy::DEADLINE};
            ep->cb->record(ret, turn);
            ep->dropHold();
            ep->stat.reject(UpWhy::DEADLINE);
            AcqConn out;
            out.why = AcqWhy::DEADLINE;
            return out;
        }
        // 半开态探针必须新建连接:池里可能积压了上游故障期间静默断掉的连接,
        // MSG_PEEK 探活抓不到无 FIN 的断连,用脏池连接会导致探针失败→熔断重开→振荡。
        bool halfOpen = (ep->cb->state() == CircuitBreaker::State::HALF_OPEN);
        bool fromPool = false;
        uint64_t begin = upMs();
        AcqWhy why = AcqWhy::NONE;
        auto conn = halfOpen ? ep->pool->connect(wait, dueMs, why)
                             : ep->pool->borrow(wait, dueMs, fromPool, why);
        if(!conn) {
            const bool local = why == AcqWhy::BUSY || why == AcqWhy::DEADLINE;
            UpRet ret{local ? UpMark::SKIP : UpMark::FAIL, acqWhy(why), 0, upMs() - begin};
            if(ret.costMs >= ep->cb->config().slowMs) ret.slow = true;
            if(local) ep->stat.reject(ret.why);
            else ep->stat.add(ret);
            ep->cb->record(ret, turn);
            ep->dropHold();
            last = why;
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [idx](const LbCand& c) { return c.index == idx; }),
                candidates.end());
            continue;
        }
        AcqConn out;
        out.endpoint = ep.get();
        static_cast<UpstreamConn&>(out) = std::move(conn);
        out.reused = fromPool;
        out.turn = turn;
        out.held = true;
        return out;
    }
    AcqConn out;
    out.why = last;
    return out;
}

void UpstreamGroup::mark(AcqConn& conn, UpRet ret) {
    if(!conn.endpoint || conn.marked) return;
    if(ret.costMs >= conn.endpoint->cb->config().slowMs) ret.slow = true;
    conn.endpoint->stat.add(ret);
    conn.endpoint->cb->record(ret, conn.turn);
    conn.marked = true;
}

void UpstreamGroup::release(AcqConn& conn, const UpRet& ret, bool reusable) {
    if(!conn.endpoint) return;
    mark(conn, ret);
    conn.endpoint->pool->put(std::move(static_cast<UpstreamConn&>(conn)), reusable);
    if(conn.held) conn.endpoint->dropHold();
    conn.endpoint = nullptr;
    conn.held = false;
}

void UpstreamGroup::release(AcqConn& conn, bool healthy, bool reusable) {
    UpRet ret;
    ret.mark = healthy ? UpMark::OK : UpMark::FAIL;
    ret.why = healthy ? UpWhy::NONE : UpWhy::CONNECT;
    release(conn, ret, reusable);
}

static std::optional<bool> check_ep_http(const Endpoint::ptr& ep, const HealthCheckConfig& cfg) {
    const auto due = upMs() + cfg.timeoutMs;
    AcqWhy why;
    auto conn = ep->pool->connect(cfg.timeoutMs, due, why);
    if(!conn) {
        if(why == AcqWhy::BUSY) return std::nullopt;
        return false;
    }
    auto& sock = conn.sock;
    auto wait = leftMs(due);
    if(!wait) return false;
    sock->setRecvTimeout(wait);
    sock->setSendTimeout(wait);
    GwRequest req;
    req.setPath(cfg.path.empty() ? "/" : cfg.path);
    req.setHeader("Host", host_port(ep->host, ep->port));
    req.setHeader("Connection", "close");
    std::string wire = req.dumpHead();
    auto send = conn.tls ? SendAll(conn.tls, wire.data(), wire.size(),
                                    BxTlsStream::TimePoint(std::chrono::milliseconds(due)))
                         : SendAll(sock, wire.data(), wire.size());
    if(wire.empty() || send <= 0) return false;
    constexpr size_t kMaxHead = 64 * 1024;
    char buf[4096];
    std::string head;
    size_t end;
    while((end = head.find("\r\n\r\n")) == std::string::npos && head.size() < kMaxHead) {
        wait = leftMs(due);
        if(!wait) return false;
        sock->setRecvTimeout(wait);
        int n = conn.tls ? conn.tls->read(buf, sizeof(buf)) : sock->recv(buf, sizeof(buf));
        if(n <= 0) return false;
        head.append(buf, n);
    }
    int status = 0;
    if(end != std::string::npos && end + 4 <= kMaxHead) {
        HttpRespParser parser(kMaxHead);
        size_t used = parser.execute(head.data(), end + 4);
        if(parser.isFinished() && !parser.hasError() && used == end + 4) {
            status = parser.getData()->getStatus();
        }
    }
    ep->lastHealthStatus.store(status, std::memory_order_relaxed);
    if(status && conn.tls) {
        auto close = std::min(BxTlsStream::TimePoint(std::chrono::milliseconds(due)),
                              std::chrono::steady_clock::now() + ep->pool->shutdownTimeout());
        conn.tls->closeNotify(close);
    }
    return status >= 200 && status < 400;
}

void UpstreamGroup::runHealthCheckOnce() {
    if(!m_health.enabled || m_retired.load()) return;
    uint32_t healthyNeed = m_health.healthyThreshold ? m_health.healthyThreshold : 1;
    uint32_t unhealthyNeed = m_health.unhealthyThreshold ? m_health.unhealthyThreshold : 1;
    for(auto& ep : m_endpoints) {
        ep->healthChecks.fetch_add(1, std::memory_order_relaxed);
        if(m_retired.load()) return;
        auto ok = check_ep_http(ep, m_health);
        if(!ok.has_value() || m_retired.load()) continue;
        if(*ok) {
            uint32_t s = ep->healthSuccesses.fetch_add(1, std::memory_order_relaxed) + 1;
            ep->healthFailures.store(0, std::memory_order_relaxed);
            if(s >= healthyNeed) {
                ep->healthy.store(true, std::memory_order_relaxed);
            }
        } else {
            ep->healthCheckFails.fetch_add(1, std::memory_order_relaxed);
            uint32_t f = ep->healthFailures.fetch_add(1, std::memory_order_relaxed) + 1;
            ep->healthSuccesses.store(0, std::memory_order_relaxed);
            if(f >= unhealthyNeed) {
                ep->healthy.store(false, std::memory_order_relaxed);
            }
        }
    }
}

void UpstreamGroup::retire() {
    m_retired = true;
    for(auto& ep : m_endpoints) ep->pool->retire();
}

} // namespace gateway
} // namespace bronx
