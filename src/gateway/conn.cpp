#include "conn.h"
#include "gateway.h"
#include "metrics.h"
#include "net_socket.h"
#include "log.h"
#include "io.h"
#include "fd_context.h"
#include "endpoint.h"
#include "trace.h"
#include "util.h"
#include <chrono>
#include <stdexcept>
#include <netinet/in.h>

namespace bronx {
namespace gateway {

static bronx::BxLogger::ptr g_logger = BRONX_LOG_NAME("system");

namespace {
constexpr size_t kShrinkCapacityThreshold = 64 * 1024;
constexpr size_t kLowUsageThreshold       = 8 * 1024;
constexpr size_t kShrinkTargetCapacity    = 8 * 1024;
constexpr size_t kShrinkReserveWritable   = 4 * 1024;
constexpr size_t kRequiredLowUsageRounds  = 4;
}

static bool resp_no_body(const GwRequest::ptr& req, int status) {
    return (req && req->getMethod() == HttpMethod::HEAD)
        || (status >= 100 && status < 200)
        || status == 204
        || status == 304;
}

GatewayConnection::GatewayConnection(std::shared_ptr<bronx::BxSocket> sock, GatewayServer* server,
                                     BxTlsStream::ptr tls, std::chrono::milliseconds shutdown)
    : m_sock(std::move(sock))
    , m_tls(std::move(tls))
    , m_shutdown(shutdown)
    , m_server(server)
    , m_input(4096) {}

void GatewayConnection::startTrace(const std::string& clientIp) {
    if(!m_request || !TraceGate::instance().on()) return;
    if(!m_trace.id) m_trace.id = TraceTag::nextId();
    m_trace.on = TraceGate::instance().want(clientIp, m_request->getPath());
    // path 已知后才允许连接级打点，不能把旧 keep-alive 请求的命中状态带到下一条。
    m_trace.connOn = m_trace.on;
    GW_TRACE(m_trace, "req  head  "
        << HttpMethodToString(m_request->getMethod()) << " " << m_request->getPath()
        << (m_request->getQuery().empty() ? "" : "?") << m_request->getQuery()
        << " framing=" << framingName(m_reqFraming) << " clen=" << m_req_clen
        << " hdrs=" << m_request->getHeaders().size()
        << " ka=" << (m_request->isClose() ? 0 : 1));
}

// keep-alive 循环驱动
void GatewayConnection::process() {
    const auto& opts = m_server->options();
    auto& metrics = GatewayMetrics::instance();
    metrics.incrConnections();
    while(true) {
        // 优雅停机:正在 drain 则不再处理新请求
        if(m_server->isDraining()) {
            break;
        }
        // keep-alive 请求数上限
        if(m_req_count >= opts.maxKeepAliveRequests) {
            break;
        }

        m_sock->setRecvTimeout(m_req_count == 0 ? opts.headerTimeoutMs : opts.idleTimeoutMs);
        m_request.reset();
        m_bodyReader.reset();
        m_writer.reset();
        m_responded = false;
        m_writeFailed = false;
        m_lastStatus = 0;
        m_cut = ReqCut::NONE;
        reset_use_round();
        m_trace.reset(m_req_count + 1);
        auto reqStart = std::chrono::steady_clock::now();

        int rt = -1;
        bool failed = false;
        try {
            rt = read_req_head();
        } catch(const std::exception&) {
            failed = true;
        }
        if(failed) handleError();
        if(rt <= 0) {
            if(rt < 0 && (m_lastStatus != 0 || m_cut != ReqCut::NONE)) {
                uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - reqStart).count();
                metrics.finishReq(ReqStage::HEAD,
                    m_writeFailed ? ReqResult::WRITE_FAIL : ReqResult::REJECT,
                    m_lastStatus, m_cut, us);
            }
            break;
        }
        ++m_req_count;

        // 交给 handler
        const auto& handler = m_server->requestHandler();
        try {
            if(handler) {
                handler(*this);
            } else {
                auto rsp = std::make_shared<GwResponse>();
                rsp->setStatus(200);
                sendResponse(rsp, "");
            }
        } catch(const std::exception&) {
            failed = true;
        }
        if(failed) handleError();

        bool stop = false;
        if(m_bodyReader && m_bodyReader->hasError() && !m_responded && !m_writeFailed) {
            int status = req_body_err_status();
            m_cut = status == 413 ? ReqCut::BODY_TOO_LARGE : ReqCut::BAD_BODY;
            sendError(status);
            stop = true;
        }

        if(!m_responded) {
            if(!m_writeFailed) {
                m_cut = ReqCut::NO_RESPONSE;
                sendError(500);
            }
            stop = true;
        }

        uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - reqStart).count();

        // 只有准备复用连接时才排空未读的正文。
        stop = stop || m_writeFailed || (m_writer && !m_writer->isDone())
            || !opts.keepAlive || m_request->isClose() || m_server->isDraining()
            || m_req_count >= opts.maxKeepAliveRequests;
        if(!stop && !drain_req_body()) {
            int status = req_body_err_status();
            if(status) m_cut = status == 413 ? ReqCut::BODY_TOO_LARGE : ReqCut::BAD_BODY;
            stop = true;
        }

        ReqResult result = m_writeFailed ? ReqResult::WRITE_FAIL
            : (m_cut != ReqCut::NONE ? ReqResult::REJECT : ReqResult::OK);
        metrics.finishReq(ReqStage::HANDLE, result, m_lastStatus, m_cut, us);

        GW_TRACE(m_trace, "req  done  status=" << m_lastStatus
                          << " cost=" << (us / 1000.0) << "ms"
                          << " cut=" << reqCutName(m_cut)
                          << (m_writeFailed ? " write_fail" : "")
                          << (stop ? " stop" : ""));

        if(stop) {
            break;
        }

        maybe_trim_buf();
    }
    GW_TRACE_C(m_trace, "conn close reqs=" << m_req_count);
    metrics.decrConnections();
    if(!m_tls) m_sock->close();
}

// <!-- PLACEHOLDER_CONN -->

int GatewayConnection::fillInput() {
    int n = m_input.fill(m_sock.get(), m_tls.get());
    if(n > 0 && m_input.readable() > m_peak_readable) {
        m_peak_readable = m_input.readable();
    }
    GW_TRACE2(m_trace, "cli  recv  n=" << n << " buf=" << m_input.readable()
                       << (n < 0 ? std::string(" errno=") + std::to_string(errno) : std::string()));
    return n;
}

void GatewayConnection::reset_use_round() {
    m_peak_readable = m_input.readable();
}

void GatewayConnection::maybe_trim_buf() {
    size_t cap = m_input.capacity();
    size_t cur = m_input.readable();
    if(cap < kShrinkCapacityThreshold) {
        m_low_use_rounds = 0;
        reset_use_round();
        return;
    }
    if(m_peak_readable > kLowUsageThreshold || cur > kLowUsageThreshold) {
        m_low_use_rounds = 0;
        reset_use_round();
        return;
    }

    ++m_low_use_rounds;
    if(m_low_use_rounds >= kRequiredLowUsageRounds) {
        // 连续低使用 + InBuf 自身滞回,避免大小请求交替时反复扩缩。
        m_input.trim(kShrinkTargetCapacity, kShrinkReserveWritable);
        m_low_use_rounds = 0;
    }
    reset_use_round();
}

// 收齐头块后解析，剩余字节留给同一消息的 BodyReader。
// 返回 1 成功 / 0 对端关闭 / <0 出错。
int GatewayConnection::read_req_head() {
    const auto& opts = m_server->options();
    // 读 socket 直到出现完整头块
    size_t headLen = 0;
    while((headLen = m_input.findHeaderEnd()) == 0) {
        // 超过头块上限 → 431
        if(m_input.readable() >= opts.maxHeaderSize) {
            m_cut = ReqCut::HEADER_TOO_LARGE;
            sendError(431);
            return -1;
        }
        int n = fillInput();
        if(n == 0) {
            if(m_input.readable() > 0) {
                m_cut = ReqCut::BAD_HEADER;
                sendError(400);
                return -1;
            }
            return 0;        // 对端正常关闭(可能是 keep-alive 等待中关闭)
        }
        if(n < 0) {
            if(m_input.readable() > 0) m_cut = ReqCut::BAD_HEADER;
            return -1;       // 错误/超时/取消
        }
    }
    // 头块到齐,单次解析(off=0)
    if(headLen > opts.maxHeaderSize) {
        m_cut = ReqCut::HEADER_TOO_LARGE;
        sendError(431);
        return -1;
    }
    auto parser = std::make_shared<HttpReqParser>(opts.maxHeaderSize, opts.maxBodySize);
    size_t used = parser->execute(m_input.peek(), headLen);
    m_input.consume(used);
    if(parser->hasError() || !parser->isFinished() || used != headLen) {
        int status = 400;
        m_cut = ReqCut::BAD_HEADER;
        switch(parser->error()) {
            case HttpParseError::HEADER_TOO_LARGE:
                m_cut = ReqCut::HEADER_TOO_LARGE;
                status = 431;
                break;
            case HttpParseError::BODY_TOO_LARGE:
                m_cut = ReqCut::BODY_TOO_LARGE;
                status = 413;
                break;
            case HttpParseError::UNSUPPORTED: status = 501; break;
            case HttpParseError::RESOURCE: status = 500; break;
            default: break;
        }
        sendError(status);
        return -1;
    }
    m_request = parser->getData();
    m_reqFraming = parser->getBodyFraming();
    m_req_clen = parser->getContentLength();
    m_bodyReader = std::make_shared<BodyReader>(std::move(parser), &m_input, m_sock.get(), m_tls.get());
    m_bodyReader->setFillObserver([this](size_t readable) {
        if(readable > m_peak_readable) {
            m_peak_readable = readable;
        }
        GW_TRACE2(m_trace, "cli  body recv buf=" << readable);
    });
    m_sock->setRecvTimeout(opts.bodyTimeoutMs);
    return 1;
}

BodyReader::ptr GatewayConnection::requestBody() {
    return m_bodyReader;
}

// keep-alive 复用前排空当前请求 body(handler 没读完的部分)
bool GatewayConnection::drain_req_body() {
    if(!m_bodyReader || m_bodyReader->isFinished()) {
        return true;
    }
    std::string sink;
    int n;
    try {
        while((n = m_bodyReader->readChunk(sink)) > 0) {
            sink.clear();
        }
    } catch(const std::exception&) {
        markWriteFail();
        return false;
    }
    return !m_bodyReader->hasError();
}

// 回写完整响应(自动 Content-Length)
int GatewayConnection::sendResponse(const GwResponse::ptr& rsp, const std::string& body) {
    rsp->setVersion(m_request ? m_request->getVersion() : 0x11);
    std::string errBody;
    bool bodyError = force_body_err(rsp, &errBody);
    const auto& outBody = bodyError ? errBody : body;
    // 是否关闭:跟随请求意图
    bool close = !m_server->options().keepAlive || !m_request || m_request->isClose();
    bool noBody = resp_no_body(m_request, rsp->getStatus());
    rsp->setClose(close);
    rsp->delHeader("Transfer-Encoding");
    if(rsp->getStatus() < 200 || rsp->getStatus() == 204) {
        rsp->delHeader("Content-Length");
    } else if(rsp->getStatus() != 304) {
        rsp->setHeader("Content-Length", std::to_string(outBody.size()));
    }
    rsp->setHeader("Connection", close ? "close" : "keep-alive");

    HttpWriter writer(*rsp, noBody);
    if(writer.hasError()) throw std::invalid_argument("response headers");
    auto send = [&](const char* data, size_t len) { return sendAll(data, len); };
    m_lastStatus = rsp->getStatus();
    int sent = SendHttpResponse(writer, outBody, send);
    if(sent <= 0) {
        markWriteFail();
        return -1;
    }
    m_responded = true;
    if(close && m_request) m_request->setClose(true);
    return sent;
}

int GatewayConnection::req_body_err_status() const {
    if(!m_bodyReader || !m_bodyReader->hasError()) {
        return 0;
    }
    switch(m_bodyReader->errorCode()) {
        case BodyReadError::TOO_LARGE: return 413;
        case BodyReadError::RESOURCE: return 500;
        default: return 400;
    }
}

bool GatewayConnection::force_body_err(const GwResponse::ptr& rsp, std::string* body) {
    int status = req_body_err_status();
    if(status == 0) return false;
    m_cut = status == 413 ? ReqCut::BODY_TOO_LARGE : ReqCut::BAD_BODY;
    if(m_request) m_request->setClose(true);
    if(rsp->getStatus() >= 400) return false;
    rsp->setStatus(status);
    rsp->setReason("");
    rsp->setHeader("Content-Type", "text/plain");
    if(body) {
        *body = std::string(HttpStatusReason(status)) + "\n";
    }
    return true;
}

static int send_timed(const BxSocket::ptr& sock, const char* data, size_t len,
                      uint64_t writeMs) {
    const uint64_t due = upMs() + writeMs;
    size_t used = 0;
    while(used < len && leftMs(due)) {
        if(!sock->isConnected()) {
            SetFiberErrno(ECANCELED);
            return -1;
        }
        int n = sock->send(data + used, len - used, MSG_DONTWAIT | MSG_NOSIGNAL);
        if(n > 0) {
            used += n;
            continue;
        }
        int error = GetFiberErrno();
        if(n < 0 && error == EINTR) continue;
        if(n == 0 || (error != EAGAIN && error != EWOULDBLOCK)) return -1;

        auto iom = BxIoManager::Current();
        uint64_t left = leftMs(due);
        if(!left) break;
        if(!iom) return -1;
        int number = sock->getSocket();
        auto fd = FdMgr::GetInstance()->get(number);
        if(!fd || fd->isClose() || sock->getSocket() != number) {
            SetFiberErrno(ECANCELED);
            return -1;
        }
        struct Wait {
            std::mutex mutex;
            bool done = false, expired = false;
        };
        auto wait = std::make_shared<Wait>();
        auto timer = iom->addTimer(left, [wait, sock]() {
            std::lock_guard lock(wait->mutex);
            if(wait->done) return;
            wait->expired = true;
            sock->close();
        });
        if(!timer) return -1;
        uint64_t old = fd->getTimeout(SO_SNDTIMEO);
        fd->setTimeout(SO_SNDTIMEO, left);
        n = SendAll(sock, data + used, len - used);
        error = n < 0 ? GetFiberErrno() : 0;
        {
            std::lock_guard lock(wait->mutex);
            wait->done = true;
            if(wait->expired) error = ETIMEDOUT;
            fd->setTimeout(SO_SNDTIMEO, old);
        }
        timer->cancel();
        if(error || n <= 0 || !leftMs(due)) {
            SetFiberErrno(error ? error : ETIMEDOUT);
            return -1;
        }
        return (int)len;
    }
    if(used == len) return (int)used;
    SetFiberErrno(ETIMEDOUT);
    return -1;
}

int GatewayConnection::sendAll(const char* data, size_t len, uint64_t writeMs) {
    int n;
    if(m_tls) {
        auto due = writeMs ? std::chrono::steady_clock::now() + std::chrono::milliseconds(writeMs)
                           : BxTlsStream::TimePoint::max();
        n = SendAll(m_tls, data, len, due);
    } else {
        n = writeMs ? send_timed(m_sock, data, len, writeMs) : SendAll(m_sock, data, len);
    }
    if(len && n <= 0) m_writeFailed = true;
    return n;
}

int GatewayConnection::sendContinue() {
    GwResponse rsp;
    rsp.setStatus(100);
    HttpWriter writer(rsp);
    return SendHttpResponse(writer, {}, [&](const char* data, size_t len) {
        return sendAll(data, len);
    });
}

int GatewayConnection::sendResponseHead(const GwResponse::ptr& rsp) {
    rsp->setVersion(m_request ? m_request->getVersion() : 0x11);
    if(force_body_err(rsp, nullptr)) {
        return sendResponse(rsp, std::string(HttpStatusReason(rsp->getStatus())) + "\n");
    }
    std::string head = rsp->dumpHead();
    if(head.empty()) throw std::invalid_argument("response headers");
    m_lastStatus = rsp->getStatus();
    int n = sendAll(head.data(), head.size());
    if(n > 0) m_responded = true;
    return n;
}

// 上游转发:回写上游响应头。保留上游状态码/头部,仅设与客户端的版本 + Connection。
int GatewayConnection::sendResponseHeadRaw(const GwResponse::ptr& rsp, uint64_t writeMs) {
    rsp->setVersion(m_request ? m_request->getVersion() : 0x11);
    if(force_body_err(rsp, nullptr)) {
        std::string body = std::string(HttpStatusReason(rsp->getStatus())) + "\n";
        sendResponse(rsp, body);
        return -1;
    }
    bool close = !m_server->options().keepAlive || !m_request || m_request->isClose();
    rsp->setHeader("Connection", close ? "close" : "keep-alive");
    if(close && m_request) m_request->setClose(true);
    auto writer = std::make_unique<HttpWriter>(*rsp, resp_no_body(m_request, rsp->getStatus()));
    if(writer->hasError()) throw std::invalid_argument("response headers");
    m_lastStatus = rsp->getStatus();
    auto send = [&](const char* data, size_t len) { return sendAll(data, len, writeMs); };
    int n = SendHttp(*writer, send);
    if(n <= 0) {
        markWriteFail();
        return -1;
    }
    m_writer = std::move(writer);
    m_responded = true;
    return n;
}

int GatewayConnection::sendBodyChunk(const char* data, size_t len) {
    return sendAll(data, len);
}

int GatewayConnection::sendStreamChunk(BodyFraming, const std::string& block, uint64_t writeMs) {
    auto send = [&](const char* data, size_t len) { return sendAll(data, len, writeMs); };
    int n = m_writer ? SendHttpBody(*m_writer, block, send) : -1;
    if(n < 0) markWriteFail();
    return n;
}

bool GatewayConnection::finishStream(BodyFraming, uint64_t writeMs) {
    if(!m_writer) return false;
    if(m_writer->isDone()) return true;
    auto send = [&](const char* data, size_t len) { return sendAll(data, len, writeMs); };
    if(FinishHttp(*m_writer, send)) return true;
    markWriteFail();
    return false;
}

void GatewayConnection::mark_raw_sent(int status) {
    m_responded = true;
    m_lastStatus = status;
    if(m_request) m_request->setClose(true);
}

void GatewayConnection::markWriteFail(int status) {
    m_writeFailed = true;
    if(status > 0) m_lastStatus = status;
    if(m_request) m_request->setClose(true);
}

std::string GatewayConnection::takeBufferedInput() {
    std::string out;
    if(m_input.readable() > 0) {
        out.assign(m_input.peek(), m_input.readable());
        m_input.consumeAll();
    }
    return out;
}

// 简单错误响应(并标记关闭连接)
void GatewayConnection::sendError(int status) {
    auto rsp = std::make_shared<GwResponse>();
    rsp->setStatus(status);
    std::string body = std::string(HttpStatusReason(status)) + "\n";
    rsp->setHeader("Content-Type", "text/plain");
    if(m_request) m_request->setClose(true);
    sendResponse(rsp, body);
}

void GatewayConnection::handleError() {
    if(m_responded) {
        markWriteFail();
        return;
    }
    if(!m_writeFailed) {
        try {
            sendError(500);
        } catch(const std::exception&) {
        }
    }
    if(m_request) m_request->setClose(true);
}

std::string GatewayConnection::peerAddr() const {
    if(!m_sock) return "";
    auto addr = m_sock->getRemoteAddress();
    if(!addr) return "";
    if(auto ip = std::dynamic_pointer_cast<bronx::BxIpAddress>(addr)) {
        if(ip->getFamily() == AF_INET) {
            std::string s = addr->toString();
            auto colon = s.rfind(':');
            return colon == std::string::npos ? s : s.substr(0, colon);
        }
        if(ip->getFamily() == AF_INET6) {
            std::string s = addr->toString();
            if(!s.empty() && s[0] == '[') {
                auto end = s.find(']');
                if(end != std::string::npos) {
                    return s.substr(1, end - 1);
                }
            }
        }
    }
    return addr->toString();
}

} // namespace gateway
} // namespace bronx
