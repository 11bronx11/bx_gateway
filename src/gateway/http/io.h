#pragma once

// 完整写出一段字节，统一处理 EINTR EAGAIN 和短写。
// 网关里所有直接写 socket 的地方都走这个，省得各写各的边界语义对不上。

#include "net_socket.h"
#include "http_write.h"
#include "util.h"
#include "fiber.h"
#include "tls_stream.h"
#include <array>
#include <cstddef>
#include <cerrno>
#include <unistd.h>

namespace bronx {
namespace gateway {

// 写满 len 字节，返回已写字节数，失败返回 -1，errno 留底层错误。
// 在 worker 里 send 经 hook 让出协程，普通线程按原生阻塞跑。
inline int SendAll(const bronx::BxSocket::ptr& sock, const char* data, size_t len) {
    if(!sock || (!data && len > 0)) {
        errno = EINVAL;
        return -1;
    }
    int64_t timeout = sock->getSendTimeout();
    if(timeout < 0) {
        timeout = 60000;
    }
    uint64_t deadline = bronx::GetCurrentMs() + (uint64_t)timeout;
    size_t sent = 0;
    while(sent < len) {
        int n = sock->send(data + sent, len - sent);
        if(n < 0 && errno == EINTR) {
            continue;
        }
        if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // hook 开启时 send 内部已经等待过事件；这里兜底非 hook 非阻塞 fd。
            if(bronx::GetCurrentMs() >= deadline) {
                errno = ETIMEDOUT;
                return -1;
            }
            usleep(1000);
            continue;
        }
        if(n <= 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return (int)sent;
}

inline int SendAll(const BxTlsStream::ptr& tls, const char* data, size_t len,
                   BxTlsStream::TimePoint due = BxTlsStream::TimePoint::max()) {
    if(due == BxTlsStream::TimePoint::max()) return tls->writeExact(data, len);
    size_t sent = 0;
    while(sent < len) {
        int n = tls->write(data + sent, len - sent, due);
        if(n <= 0) return -1;
        sent += n;
    }
    return int(sent);
}

// Visitor 的暂存区在 next 返回后才交给 socket。
template<class Send>
int SendHttp(HttpWriter& writer, const Send& send) {
    int sent = 0;
    std::array<char, HttpWriter::BlockSize> buf;
    for(auto part = writer.next(buf); !part.empty(); part = writer.next(buf)) {
        while(!part.empty()) {
            int n = send(part.data(), part.size());
            if(n <= 0 || static_cast<size_t>(n) > part.size()) return -1;
            writer.consume(static_cast<size_t>(n));
            sent += n;
            part.remove_prefix(static_cast<size_t>(n));
        }
    }
    return writer.hasError() ? -1 : sent;
}

template<class Send>
int SendHttpBody(HttpWriter& writer, std::string_view body, const Send& send) {
    int sent = 0;
    while(!body.empty()) {
        auto block = body.substr(0, HttpWriter::BlockSize);
        if(!writer.write(block)) return -1;
        int n = SendHttp(writer, send);
        if(n < 0) return -1;
        sent += n;
        body.remove_prefix(block.size());
    }
    return sent;
}

template<class Send>
bool FinishHttp(HttpWriter& writer, const Send& send) {
    return writer.finish() && SendHttp(writer, send) >= 0 && writer.isDone();
}

template<class Send>
int SendHttpResponse(HttpWriter& writer, std::string_view body, const Send& send) {
    if(writer.prepare(body)) return SendHttp(writer, send);
    int n = SendHttp(writer, send);
    if(n <= 0) return -1;
    if(writer.isDone()) return n;
    int bytes = SendHttpBody(writer, body, send);
    return bytes >= 0 && FinishHttp(writer, send) ? n + bytes : -1;
}

inline int SendHttpResponse(const BxSocket::ptr& sock, const GwResponse& rsp,
                            std::string_view body, bool head = false) {
    HttpWriter writer(rsp, head);
    auto send = [&](const char* data, size_t len) { return SendAll(sock, data, len); };
    return SendHttpResponse(writer, body, send);
}

} // namespace gateway
} // namespace bronx
