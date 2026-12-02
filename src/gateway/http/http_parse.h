#pragma once

#include "http_msg.h"
#include <memory>

namespace bronx {
namespace gateway {

enum class BodyFraming {
    NONE,
    CONTENT_LENGTH,
    CHUNKED,
    UNTIL_CLOSE,
};

enum class HttpParseError {
    NONE,
    MALFORMED,
    HEADER_TOO_LARGE,
    BODY_TOO_LARGE,
    UNSUPPORTED,
    RESOURCE,
};

class HttpParser {
public:
    using ptr = std::shared_ptr<HttpParser>;
    virtual ~HttpParser();

    // 每次传未消费字节。返回实际消费量，未消费的尾部留待下次。
    // 头阶段在头结束时停止，即使输入已包含 body。
    size_t execute(const char* data, size_t len);
    bool isFinished() const;
    bool isDone() const;
    bool hasError() const { return error() != HttpParseError::NONE; }
    HttpParseError error() const;

    BodyFraming getBodyFraming() const;
    uint64_t getContentLength() const;

    // 头完成后投喂 body。produced 是写入 out 的字节数。
    size_t readBody(const char* data, size_t len, char* out, size_t cap, size_t& produced);
    void finishInput();

protected:
    struct Impl;
    explicit HttpParser(std::unique_ptr<Impl> parser);
    std::unique_ptr<Impl> m_parser;
};

class HttpReqParser : public HttpParser {
public:
    using ptr = std::shared_ptr<HttpReqParser>;
    explicit HttpReqParser(size_t maxHead = 8192, uint64_t maxBody = 16 * 1024 * 1024);
    GwRequest::ptr getData() const;
};

class HttpRespParser : public HttpParser {
public:
    using ptr = std::shared_ptr<HttpRespParser>;
    explicit HttpRespParser(size_t maxHead = 64 * 1024, bool head = false);
    GwResponse::ptr getData() const;
};

} // namespace gateway
} // namespace bronx
