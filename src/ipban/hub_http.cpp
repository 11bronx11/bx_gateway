#include "hub_http.h"
#include "http_parse.h"
#include "io.h"
#include <algorithm>
#include <sstream>

namespace bronx {
namespace ipban {

static void reply(const bronx::BxSocket::ptr& sock, int code,
                  const char* text, const std::string& body,
                  uint8_t version = 0x11, bool head = false) {
    gateway::GwResponse rsp;
    rsp.setStatus(code);
    rsp.setVersion(version);
    rsp.setReason(text);
    rsp.setHeader("Content-Type", "text/plain; charset=utf-8");
    rsp.setHeader("Content-Length", std::to_string(body.size()));
    rsp.setHeader("Connection", "close");
    gateway::SendHttpResponse(sock, rsp, body, head);
}

static std::string metrics(const HubStat& s) {
    static const char* src[] = {"waf", "rate", "biz", "admin", "static", "emerg"};
    static const char* result[] = {"ok", "ignored", "failed"};
    static const char* op[] = {"put", "del", "expire"};
    static const char* err[] = {"frame", "msg", "ack_timeout", "pong_timeout", "forced"};
    static const char* le[] = {
        "0.001", "0.005", "0.01", "0.025", "0.05",
        "0.1", "0.25", "0.5", "1", "+Inf"
    };
    std::ostringstream out;
    out << "# TYPE ipban_hub_up gauge\n"
        << "ipban_hub_up " << (s.up ? 1 : 0) << "\n"
        << "# TYPE ipban_hub_version gauge\n"
        << "ipban_hub_version " << s.version << "\n"
        << "# TYPE ipban_hub_rules gauge\n"
        << "ipban_hub_rules " << s.rules << "\n"
        << "# TYPE ipban_hub_expiry_queue gauge\n"
        << "ipban_hub_expiry_queue " << s.expiry << "\n"
        << "# TYPE ipban_hub_sessions gauge\n"
        << "ipban_hub_sessions " << s.sessions << "\n"
        << "# TYPE ipban_hub_sessions_peak gauge\n"
        << "ipban_hub_sessions_peak " << s.sessionsPeak << "\n"
        << "# TYPE ipban_hub_link_total counter\n";
    for(size_t i = 0; i < 3; ++i)
        out << "ipban_hub_link_total{result=\"" << result[i] << "\"} " << s.links[i] << "\n";
    out << "# TYPE ipban_hub_link_errors_total counter\n";
    for(size_t i = 0; i < 5; ++i)
        out << "ipban_hub_link_errors_total{kind=\"" << err[i] << "\"} " << s.linkErr[i] << "\n";
    out << "# TYPE ipban_hub_risks_total counter\n";
    for(size_t si = 0; si < 6; ++si) {
        for(size_t ri = 0; ri < 3; ++ri) {
            out << "ipban_hub_risks_total{result=\"" << result[ri]
                << "\",source=\"" << src[si] << "\"} " << s.risks[si * 3 + ri] << "\n";
        }
    }
    out << "# TYPE ipban_hub_changes_total counter\n";
    for(size_t si = 0; si < 6; ++si) {
        for(size_t oi = 0; oi < 3; ++oi) {
            out << "ipban_hub_changes_total{op=\"" << op[oi]
                << "\",source=\"" << src[si] << "\"} " << s.changes[si * 3 + oi] << "\n";
        }
    }
    out << "# TYPE ipban_hub_db_enabled gauge\n"
        << "ipban_hub_db_enabled " << (s.db.enabled ? 1 : 0) << "\n"
        << "# TYPE ipban_hub_db_ok gauge\n"
        << "ipban_hub_db_ok " << (s.db.ok ? 1 : 0) << "\n"
        << "# TYPE ipban_hub_db_pending gauge\n"
        << "ipban_hub_db_pending " << s.db.pending << "\n"
        << "# TYPE ipban_hub_db_writes_total counter\n";
    for(size_t oi = 0; oi < 3; ++oi) {
        for(size_t ri = 0; ri < 3; ++ri) {
            out << "ipban_hub_db_writes_total{op=\"" << op[oi]
                << "\",result=\"" << result[ri] << "\"} "
                << s.db.writes[oi * 3 + ri] << "\n";
        }
    }
    out << "# TYPE ipban_hub_db_restore_total counter\n";
    for(size_t i = 0; i < 3; ++i)
        out << "ipban_hub_db_restore_total{result=\"" << result[i] << "\"} " << s.db.restore[i] << "\n";
    out << "# TYPE ipban_hub_db_restore_rules gauge\n"
        << "ipban_hub_db_restore_rules " << s.db.restoreRules << "\n"
        << "# TYPE ipban_hub_db_write_seconds histogram\n";
    uint64_t sum = 0;
    for(size_t i = 0; i < 10; ++i) {
        sum += s.db.time[i];
        out << "ipban_hub_db_write_seconds_bucket{le=\"" << le[i] << "\"} " << sum << "\n";
    }
    out << "ipban_hub_db_write_seconds_sum " << (double)s.db.timeUs / 1000000.0 << "\n"
        << "ipban_hub_db_write_seconds_count " << s.db.timeCount << "\n";
    return out.str();
}

HubHttp::HubHttp(Daemon* daemon, bronx::BxIoManager* iom)
    : bronx::BxTcpServer(iom, iom), m_daemon(daemon) {
    type_ = "banhub_http";
    setRecvTimeout(3000);
    TcpServerOptions opts;
    opts.maxConnections = 64;
    opts.drainTimeoutMs = 1000;
    setOptions(opts);
}

void HubHttp::onConnection(bronx::BxSocket::ptr client) {
    constexpr size_t kMaxHead = 4096;
    std::string head;
    head.reserve(1024);
    char buf[512];
    size_t end;
    while((end = head.find("\r\n\r\n")) == std::string::npos && head.size() < kMaxHead) {
        int n = client->recv(buf, std::min(sizeof(buf), kMaxHead - head.size()));
        if(n <= 0) return;
        head.append(buf, n);
    }
    if(end == std::string::npos) {
        reply(client, 431, "Request Header Fields Too Large", "header too large\n");
        return;
    }
    gateway::HttpReqParser parser(kMaxHead, UINT64_MAX);
    size_t used = parser.execute(head.data(), end + 4);
    if(parser.hasError() || !parser.isFinished() || used != end + 4) {
        int status = parser.error() == gateway::HttpParseError::RESOURCE ? 500
            : (parser.error() == gateway::HttpParseError::UNSUPPORTED ? 501 : 400);
        reply(client, status, gateway::HttpStatusReason(status), "invalid request\n");
        return;
    }
    auto req = parser.getData();
    bool get = req->getMethod() == gateway::HttpMethod::GET && !req->hasQuery();
    HubStat stat = m_daemon ? m_daemon->hubStat() : HubStat{};
    if(get && req->getPath() == "/healthz") {
        bool ok = stat.up && (!stat.db.enabled || stat.db.ok);
        reply(client, ok ? 200 : 503, ok ? "OK" : "Unavailable", ok ? "ok\n" : "db failed\n",
              req->getVersion());
        return;
    }
    if(get && req->getPath() == "/metrics") {
        reply(client, 200, "OK", metrics(stat), req->getVersion());
        return;
    }
    reply(client, 404, "Not Found", "not found\n", req->getVersion(),
          req->getMethod() == gateway::HttpMethod::HEAD);
}

} // namespace ipban
} // namespace bronx
