#pragma once

// 把 HTTP body 当成流来读，不整块进内存。驱动同一消息的 parser 从 InBuf 加 socket 边读边产 chunk，
// 内存只持一块，转发循环拿一块写一块，SSE 也能转。
// CL 读够长度结束，chunked 解到 0 长度块，until-close 读到对端关闭，单协程独占不加锁。

#include "buf.h"
#include "http_parse.h"   // BodyFraming
#include <string>
#include <memory>
#include <cstdint>
#include <functional>
#include <utility>

namespace bronx {
class BxSocket;
namespace gateway {

enum class BodyReadError {
    NONE,
    IO,
    MALFORMED,
    TOO_LARGE,
    RESOURCE,
};

// 流式 body 读取器
class BodyReader {
public:
    using ptr = std::shared_ptr<BodyReader>;

    BodyReader(HttpParser::ptr parser, InBuf* buf, bronx::BxSocket* sock,
               bronx::Stream* stream = nullptr);

    // 返回 >0 本次追加的字节数，=0 消息完整结束，<0 出错。
    int readChunk(std::string& out);

    bool isFinished() const { return m_parser->isDone(); }
    bool hasError() const { return errorCode() != BodyReadError::NONE; }
    BodyReadError errorCode() const;
    int ioError() const { return m_ioError; }
    void setFillObserver(std::function<void(size_t)> cb) { m_onFill = std::move(cb); }

private:
    int fill();

    HttpParser::ptr m_parser;
    InBuf* m_buf;
    bronx::BxSocket* m_sock;
    bronx::Stream* m_stream;
    std::function<void(size_t)> m_onFill;
    int m_ioError = 0;
};

} // namespace gateway
} // namespace bronx
