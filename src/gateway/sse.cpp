#include "sse.h"
#include "conn.h"
#include "ctx.h"
#include "fd_context.h"
#include "fiber_sync.h"
#include "mw.h"
#include "net_socket.h"
#include "reactor.h"
#include "util.h"
#include <deque>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <strings.h>

namespace bronx {
namespace gateway {

bool isSse(std::string_view type) {
    type = type.substr(0, type.find(';'));
    auto first = type.find_first_not_of(" \t");
    if(first == type.npos) return false;
    type = type.substr(first, type.find_last_not_of(" \t") - first + 1);
    return type.size() == 17 && strncasecmp(type.data(), "text/event-stream", type.size()) == 0;
}

const char* sseEndName(SseEnd end) {
    switch(end) {
        case SseEnd::NORMAL: return "normal";
        case SseEnd::UPSTREAM: return "upstream";
        case SseEnd::DOWNSTREAM: return "downstream";
        case SseEnd::READ_TIMEOUT: return "read_timeout";
        case SseEnd::WRITE_TIMEOUT: return "write_timeout";
        case SseEnd::LIFETIME: return "lifetime";
        case SseEnd::STOP: return "stop";
        case SseEnd::COUNT: break;
    }
    return "unknown";
}

struct SseWatch::State : std::enable_shared_from_this<State> {
    BxSocket::ptr client, upstream;
    BxFdCtx::ptr fdCtx;
    BxIoManager* iom = nullptr;
    BxTimer::ptr timer;
    std::function<void()> wake;
    std::mutex mutex;
    int fd = -1;
    bool armed = false, done = false, active = false, body = false;
    uint64_t start = 0;
    uint32_t maxMs = 0;
    SseEnd end = SseEnd::NORMAL;

    void stop(SseEnd why) {
        if(done || end != SseEnd::NORMAL) return;
        end = why;
        if(upstream) upstream->close();
        if(why != SseEnd::STOP) client->close();
        if(wake) wake();
    }

    bool watch() {
        if(!iom || !fdCtx || client->getSocket() != fd) return false;
        auto weak = weak_from_this();
        return iom->armEvent(fd, BxIoManager::EV_HUP, [weak]() {
            if(auto state = weak.lock()) state->hangup();
        }, fdCtx) == 0;
    }

    void hangup() {
        std::lock_guard lock(mutex);
        armed = false;
        if(done || end != SseEnd::NORMAL) return;
        if(!client->isConnected()) {
            stop(SseEnd::STOP);
            return;
        }
        // A queued readiness record can outlive the fd that generated it.
        pollfd pfd{fd, 0, 0};
        int ready;
        {
            std::lock_guard fdLock(fdCtx->eventMutex());
            ready = fdCtx->isClose() ? -1 : ::poll(&pfd, 1, 0);
        }
        if(ready > 0 && (pfd.revents & (POLLERR | POLLHUP))) {
            stop(SseEnd::DOWNSTREAM);
        } else {
            armed = watch();
            if(!armed) stop(SseEnd::STOP);
        }
    }
};

SseWatch::SseWatch(const BxSocket::ptr& client, const BxSocket::ptr& upstream,
                   uint32_t maxMs, std::function<void()> wake)
    : m_state(std::make_shared<State>()) {
    auto& s = *m_state;
    s.client = client;
    s.upstream = upstream;
    s.wake = std::move(wake);
    s.maxMs = maxMs;
    s.iom = BxIoManager::Current();
    s.fd = client->getSocket();
    s.fdCtx = FdMgr::GetInstance()->get(s.fd);
    std::lock_guard lock(s.mutex);
    s.armed = s.watch();
    if(!s.armed) {
        s.stop(SseEnd::STOP);
    }
}

SseWatch::~SseWatch() {
    finish(SseEnd::STOP);
}

void SseWatch::established(uint64_t headMs) {
    auto& s = *m_state;
    std::lock_guard lock(s.mutex);
    s.start = upMs();
    s.active = true;
    GatewayMetrics::instance().sseOpen(headMs);
    if(s.maxMs && s.end == SseEnd::NORMAL) {
        std::weak_ptr<State> weak = m_state;
        s.timer = s.iom->addTimer(s.maxMs, [weak]() {
            if(auto state = weak.lock()) {
                std::lock_guard lock(state->mutex);
                state->stop(SseEnd::LIFETIME);
            }
        });
        if(!s.timer) s.stop(SseEnd::STOP);
    }
}

void SseWatch::firstBody() {
    auto& s = *m_state;
    if(s.body) return;
    s.body = true;
    GatewayMetrics::instance().sseFirst(upMs() - s.start);
}

SseEnd SseWatch::reason() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->end;
}

SseEnd SseWatch::finish(SseEnd result) {
    auto& s = *m_state;
    std::lock_guard lock(s.mutex);
    if(s.done) return s.end;
    s.done = true;
    // A timed write can close the socket to wake the blocked syscall.
    if(s.end == SseEnd::NORMAL || (s.end == SseEnd::STOP && result == SseEnd::WRITE_TIMEOUT)) {
        s.end = result;
    }
    if(s.timer) s.timer->cancel();
    if(s.armed) {
        std::lock_guard fdLock(s.fdCtx->eventMutex());
        if(!s.fdCtx->isClose()) s.iom->dropEvent(s.fd, BxIoManager::EV_HUP);
    }
    if(s.active) GatewayMetrics::instance().sseClose(s.end, upMs() - s.start);
    return s.end;
}

static bool valid_utf8(std::string_view text) {
    for(size_t i = 0; i < text.size();) {
        auto lead = (unsigned char)text[i++];
        if(lead < 0x80) continue;
        size_t n;
        unsigned char lo = 0x80, hi = 0xbf;
        if(lead >= 0xc2 && lead <= 0xdf) {
            n = 1;
        } else if(lead >= 0xe0 && lead <= 0xef) {
            n = 2;
            if(lead == 0xe0) lo = 0xa0;
            if(lead == 0xed) hi = 0x9f;
        } else if(lead >= 0xf0 && lead <= 0xf4) {
            n = 3;
            if(lead == 0xf0) lo = 0x90;
            if(lead == 0xf4) hi = 0x8f;
        } else {
            return false;
        }
        if(n > text.size() - i) return false;
        auto next = (unsigned char)text[i++];
        if(next < lo || next > hi) return false;
        for(size_t j = 1; j < n; ++j) {
            if(((unsigned char)text[i++] & 0xc0) != 0x80) return false;
        }
    }
    return true;
}

bool SseWriter::encode(const SseEvent& evt, size_t limit, std::string& out) {
    std::string buf;
    auto append = [&](std::string_view val) {
        if(val.size() > limit - buf.size()) return false;
        buf.append(val);
        return true;
    };
    auto field = [&](std::string_view prefix, std::string_view val) {
        return append(prefix) && append(val) && append("\n");
    };
    auto valid = [limit](const std::optional<std::string>& value) {
        return !value || (value->size() <= limit && valid_utf8(*value));
    };
    if(!valid(evt.data) || !valid(evt.event) || !valid(evt.id)) return false;
    if(evt.event && (evt.event->find_first_of("\r\n") != std::string::npos
                    || !field("event: ", *evt.event))) return false;
    if(evt.id && (evt.id->find_first_of("\r\n") != std::string::npos
                 || evt.id->find('\0') != std::string::npos || !field("id: ", *evt.id))) return false;
    if(evt.retryMs && !field("retry: ", std::to_string(*evt.retryMs))) return false;
    if(evt.data) {
        std::string_view data = *evt.data;
        size_t pos = 0;
        while(true) {
            size_t end = data.find_first_of("\r\n", pos);
            if(!field("data: ", data.substr(pos, end == data.npos ? end : end - pos))) return false;
            if(end == data.npos) break;
            pos = end + 1;
            if(data[end] == '\r' && pos < data.size() && data[pos] == '\n') ++pos;
        }
    }
    if(buf.empty() || !append("\n")) return false;
    out.swap(buf);
    return true;
}

struct SseQueue::Impl {
    explicit Impl(size_t eventBytes, size_t queueBytes)
        : eventBytes(eventBytes), queueBytes(queueBytes) {}
    const size_t eventBytes, queueBytes;
    size_t bytes = 0;
    std::deque<std::string> items;
    std::mutex mutex;
    FiberCondition readable, writable;
    bool finished = false, cancelled = false, attached = false, heartbeat = false;
};

SseQueue::SseQueue(size_t eventBytes, size_t queueBytes)
    : m_impl(std::make_shared<Impl>(eventBytes, queueBytes)) {
    if(!eventBytes || eventBytes > queueBytes) throw std::invalid_argument("invalid SSE queue limits");
}
SseQueue::~SseQueue() = default;

SsePush SseQueue::push(const SseEvent& evt, uint32_t waitMs) {
    auto& q = *m_impl;
    std::string buf;
    if(!SseWriter::encode(evt, q.eventBytes, buf)) return SsePush::INVALID;
    auto fits = [&]() { return q.items.size() < 256 && buf.size() <= q.queueBytes - q.bytes; };
    std::unique_lock lock(q.mutex);
    if(!q.finished && !fits() && waitMs && BxIoManager::Current()) {
        auto expired = std::make_shared<bool>(false);
        std::weak_ptr<Impl> weak = m_impl;
        auto timer = BxIoManager::Current()->addTimer(waitMs, [weak, expired]() {
            if(auto queue = weak.lock()) {
                std::lock_guard lock(queue->mutex);
                *expired = true;
                queue->writable.notify_all();
            }
        });
        if(timer) {
            struct CancelTimer {
                BxTimer::ptr& timer;
                ~CancelTimer() { timer->cancel(); }
            } cancel{timer};
            q.writable.wait(lock, [&]() { return q.finished || *expired || fits(); });
            if(*expired && !q.finished) return SsePush::FULL;
        }
    }
    if(q.finished) return SsePush::CLOSED;
    if(!fits()) return SsePush::FULL;
    q.items.push_back(std::move(buf));
    q.bytes += q.items.back().size();
    q.readable.notify_one();
    return SsePush::OK;
}

void SseQueue::finish() {
    auto& q = *m_impl;
    std::lock_guard lock(q.mutex);
    q.finished = true;
    q.readable.notify_all();
    q.writable.notify_all();
}

void SseQueue::cancel() {
    auto& q = *m_impl;
    std::lock_guard lock(q.mutex);
    q.cancelled = q.finished = true;
    q.items.clear();
    q.bytes = 0;
    q.readable.notify_all();
    q.writable.notify_all();
}

bool sendSse(ReqCtx& ctx, const std::shared_ptr<SseQueue>& queue,
             uint32_t heartbeatMs, const SsePolicy& policy) {
    auto conn = ctx.connection();
    auto req = ctx.request();
    auto iom = BxIoManager::Current();
    if(!queue || !conn || !req || !iom || !conn->socket()->isConnected()
       || ctx.respState() != RespState::OPEN || req->getMethod() == HttpMethod::HEAD) return false;
    auto reader = ctx.requestBody();
    if(reader && (reader->hasError() || !reader->isFinished())) return false;

    auto rsp = std::make_shared<GwResponse>();
    rsp->setStatus(200);
    applyHeaders(ctx, rsp);
    rsp->setHeader("Content-Type", "text/event-stream; charset=utf-8");
    rsp->setHeader("Cache-Control", "no-cache, no-transform");
    rsp->setHeader("X-Accel-Buffering", "no");
    rsp->delHeader("Content-Length");
    rsp->delHeader("Transfer-Encoding");
    auto framing = BodyFraming::UNTIL_CLOSE;
    if(req->getVersion() == 0x11) {
        framing = BodyFraming::CHUNKED;
        rsp->setHeader("Transfer-Encoding", "chunked");
    } else {
        req->setClose(true);
    }

    auto& q = *queue->m_impl;
    {
        std::lock_guard lock(q.mutex);
        if(q.attached) return false;
        q.attached = true;
    }
    struct CloseQueue {
        const std::shared_ptr<SseQueue>& queue;
        ~CloseQueue() { queue->cancel(); }
    } close{queue};
    SseWatch watch(conn->socket(), {}, policy.maxMs, [queue]() { queue->cancel(); });
    ctx.setResponse(rsp);
    if(watch.reason() != SseEnd::NORMAL || conn->sendResponseHeadRaw(rsp, policy.writeMs) <= 0) {
        writeFail(ctx);
        return false;
    }
    ctx.setHandled(true);
    ctx.commitResp(RespState::STREAM, rsp->getStatus(), bronx::GetCurrentMs());
    watch.established(ctx.commitMs() - ctx.startMs());

    BxTimer::ptr heartbeat;
    if(heartbeatMs) {
        std::weak_ptr<SseQueue> weak = queue;
        heartbeat = iom->addTimer(heartbeatMs, [weak]() {
            if(auto queue = weak.lock()) {
                auto& q = *queue->m_impl;
                std::lock_guard lock(q.mutex);
                if(!q.finished) {
                    q.heartbeat = true;
                    q.readable.notify_one();
                }
            }
        }, true);
    }
    struct CancelTimer {
        BxTimer::ptr& timer;
        ~CancelTimer() { if(timer) timer->cancel(); }
    } cancelTimer{heartbeat};

    SseEnd end = SseEnd::NORMAL;
    while(true) {
        std::string block;
        {
            std::unique_lock lock(q.mutex);
            q.readable.wait(lock, [&]() { return q.finished || !q.items.empty() || q.heartbeat; });
            if(q.cancelled) break;
            if(!q.items.empty()) {
                block = std::move(q.items.front());
                q.items.pop_front();
                q.bytes -= block.size();
                q.writable.notify_all();
            } else if(q.finished) {
                break;
            } else {
                block = ": heartbeat\n\n";
            }
            q.heartbeat = false;
        }
        if(conn->sendStreamChunk(framing, block, policy.writeMs) <= 0) {
            end = GetFiberErrno() == ETIMEDOUT ? SseEnd::WRITE_TIMEOUT : SseEnd::DOWNSTREAM;
            break;
        }
        watch.firstBody();
        if(heartbeat) heartbeat->refresh();
    }
    if(end == SseEnd::NORMAL && watch.reason() == SseEnd::NORMAL
       && !conn->finishStream(framing, policy.writeMs)) {
        end = GetFiberErrno() == ETIMEDOUT ? SseEnd::WRITE_TIMEOUT : SseEnd::DOWNSTREAM;
    }
    if(watch.finish(end) == SseEnd::NORMAL) return true;
    writeFail(ctx);
    return false;
}

} // namespace gateway
} // namespace bronx
