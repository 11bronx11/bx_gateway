#pragma once

#include "http_msg.h"
#include <cstddef>
#include <memory>
#include <span>
#include <string_view>

namespace bronx {
namespace gateway {

class HttpWriter {
public:
    static constexpr size_t BlockSize = 4096;

    explicit HttpWriter(const GwRequest& req, bool headOnly = false);
    explicit HttpWriter(const GwResponse& rsp, bool headOnly = false);
    ~HttpWriter();

    // 将待发送的字节写入 out。consume 只推进实际写出的字节。
    std::string_view next(std::span<char> out);
    void consume(size_t len);
    // 正文由调用方持有，直到当前块完全写出或放弃 writer。
    bool prepare(std::string_view body);
    bool write(std::string_view block);
    bool finish();

    bool isDone() const;
    bool hasError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_writer;
};

} // namespace gateway
} // namespace bronx
