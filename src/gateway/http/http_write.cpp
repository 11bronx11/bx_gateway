#include "http_write.h"
#include <boost/beast/http/buffer_body.hpp>
#include <boost/beast/http/rfc7230.hpp>
#include <boost/beast/http/serializer.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <memory_resource>
#include <tuple>
#include <type_traits>

namespace bronx {
namespace gateway {

namespace http = boost::beast::http;
using boost::beast::error_code;

namespace {

static bool is_token(std::string_view s) {
    if(s.empty()) return false;
    for(unsigned char c : s) {
        if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) continue;
        if(c == 0 || std::string_view("!#$%&'*+-.^`_|~").find(c) == s.npos) return false;
    }
    return true;
}

static bool valid_value(std::string_view s) {
    for(unsigned char c : s) {
        if((c < ' ' && c != '\t') || c == 127) return false;
    }
    return true;
}

static bool parse_length(std::string_view value, uint64_t& length) {
    auto tokens = http::opt_token_list(value);
    if(!http::validate_list(tokens)) return false;
    size_t count = 0;
    for(auto token : tokens) {
        uint64_t n = 0;
        auto end = token.data() + token.size();
        auto [p, ec] = std::from_chars(token.data(), end, n);
        if(ec != std::errc{} || p != end || (count && n != length)) return false;
        length = n;
        ++count;
    }
    return count == 1 + static_cast<size_t>(std::count(value.begin(), value.end(), ','));
}

} // namespace

struct HttpWriter::Impl {
    template<bool Request> struct Writer;
    virtual ~Impl() = default;
    virtual void next(std::span<char> out) = 0;
    virtual void consume(size_t len) = 0;
    virtual bool prepare(std::string_view body) = 0;
    virtual void write(std::string_view block) = 0;
    virtual void finish() = 0;
    virtual bool done() const = 0;

    size_t pending = 0;
    bool error = false;
};

template<bool Request>
struct HttpWriter::Impl::Writer : Impl {
    using Msg = std::conditional_t<Request, GwRequest, GwResponse>;
    using Alloc = std::pmr::polymorphic_allocator<char>;
    using Fields = http::basic_fields<Alloc>;

    Writer(const Msg& msg, bool headOnly)
        : m_msg(std::piecewise_construct, std::tuple<>{}, std::make_tuple(Alloc(&m_mem)))
        , m_serializer(m_msg), m_headOnly(headOnly) {
        error = !set_head(msg);
        m_serializer.split(true);
    }

    void next(std::span<char> out) override {
        if(error || done()) return;
        pending = 0;
        m_started = true;
        m_serializer.limit(out.size());
        try {
            error_code ec;
            m_serializer.next(ec, [&](error_code&, const auto& buffers) {
                pending = boost::asio::buffer_copy(boost::asio::buffer(out.data(), out.size()), buffers);
            });
            if(ec == http::error::need_buffer && !m_finishing) {
                m_msg.body().data = nullptr;
            } else if(ec || (!pending && !done())) {
                error = true;
            }
        } catch(const std::exception&) {
            error = true;
        }
    }

    void consume(size_t len) override {
        if(error || !len) return;
        if(len > pending) {
            error = true;
            return;
        }
        m_serializer.consume(len);
        pending -= len;
    }

    bool prepare(std::string_view body) override {
        if(m_headOnly || m_started || m_finishing || body.size() > BlockSize) return false;
        if(m_hasLength && body.size() != m_length) {
            error = true;
            return false;
        }
        if(!body.empty()) set_body(body);
        m_msg.body().more = false;
        m_serializer.split(false);
        m_finishing = true;
        return true;
    }

    void write(std::string_view block) override {
        if(block.empty()) return;
        if(!m_serializer.is_header_done() || m_headOnly || m_finishing
            || block.size() > BlockSize || (m_hasLength && block.size() > m_length - m_written)
            || body_pending()) {
            error = true;
            return;
        }
        set_body(block);
        m_msg.body().more = true;
        m_written += block.size();
    }

    void finish() override {
        if(m_headOnly || m_finishing) return;
        if(!m_serializer.is_header_done() || (m_hasLength && m_written != m_length)
            || body_pending()) {
            error = true;
            return;
        }
        m_finishing = true;
        m_msg.body().more = false;
    }

    bool done() const override {
        return pending == 0 && (m_headOnly ? m_serializer.is_header_done() : m_serializer.is_done());
    }

private:
    bool body_pending() {
        if(pending) return true;
        if(!m_msg.body().data) return false;
        // 当前片段可能恰好耗尽整块。让 Beast 确认是否还剩待发送字节。
        std::array<char, 1> probe;
        next(probe);
        return error || pending != 0;
    }

    void set_body(std::string_view body) {
        // Beast 的 buffer_body 共用读写类型，serializer 只读取这块数据。
        m_msg.body().data = const_cast<char*>(body.data());
        m_msg.body().size = body.size();
    }

    bool set_head(const Msg& msg) {
        if(msg.getVersion() != 0x10 && msg.getVersion() != 0x11) return false;
        m_msg.version(msg.getVersion() == 0x10 ? 10 : 11);
        bool forbidFraming = false;
        if constexpr(Request) {
            std::string_view method = msg.getMethodRaw().empty()
                ? HttpMethodToString(msg.getMethod()) : std::string_view(msg.getMethodRaw());
            std::string target = msg.getPath();
            if(msg.hasQuery()) target += "?" + msg.getQuery();
            if(!is_token(method) || target.empty()) return false;
            for(unsigned char c : target) {
                if(c <= ' ' || c == 127 || c == '#') return false;
            }
            m_msg.method_string(method);
            m_msg.target(target);
        } else {
            int status = msg.getStatus();
            std::string_view reason = msg.getReason().empty()
                ? HttpStatusReason(status) : std::string_view(msg.getReason());
            if(status < 100 || status > 999 || !valid_value(reason)) return false;
            m_msg.result(static_cast<unsigned>(status));
            m_msg.reason(reason);
            forbidFraming = status < 200 || status == 204;
            m_headOnly = m_headOnly || forbidFraming || status == 304;
        }

        bool chunked = false;
        auto insert = [&](const auto& headers) {
            for(const auto& [key, value] : headers) {
                if(!is_token(key) || !valid_value(value)) return false;
                if(boost::beast::iequals(key, "Content-Length")) {
                    uint64_t len = 0;
                    if(forbidFraming || !parse_length(value, len)
                        || (m_hasLength && len != m_length)) return false;
                    if(m_hasLength) continue;
                    m_hasLength = true;
                    m_length = len;
                    m_msg.insert(key, std::to_string(len));
                    continue;
                } else if(boost::beast::iequals(key, "Transfer-Encoding")) {
                    if(forbidFraming || chunked || m_msg.version() == 10
                        || !boost::beast::iequals(value, "chunked")) return false;
                    chunked = true;
                }
                m_msg.insert(key, value);
            }
            return true;
        };
        bool ok = msg.getHeaderList().empty() ? insert(msg.getHeaders()) : insert(msg.getHeaderList());
        if constexpr(Request) {
            // 请求无分帧字段时只允许空 body。
            if(!chunked) m_hasLength = true;
        }
        return ok && !(chunked && m_hasLength);
    }

    alignas(std::max_align_t) std::array<std::byte, 1024> m_fields;
    std::pmr::monotonic_buffer_resource m_mem{m_fields.data(), m_fields.size(),
                                               std::pmr::new_delete_resource()};
    http::message<Request, http::buffer_body, Fields> m_msg;
    mutable http::serializer<Request, http::buffer_body, Fields> m_serializer;
    uint64_t m_length = 0;
    uint64_t m_written = 0;
    bool m_hasLength = false;
    bool m_headOnly;
    bool m_started = false;
    bool m_finishing = false;
};

HttpWriter::HttpWriter(const GwRequest& req, bool headOnly)
    : m_writer(std::make_unique<Impl::Writer<true>>(req, headOnly)) {}
HttpWriter::HttpWriter(const GwResponse& rsp, bool headOnly)
    : m_writer(std::make_unique<Impl::Writer<false>>(rsp, headOnly)) {}
HttpWriter::~HttpWriter() = default;

std::string_view HttpWriter::next(std::span<char> out) {
    if(out.empty()) return {};
    m_writer->next(out);
    if(hasError()) return {};
    return {out.data(), m_writer->pending};
}

void HttpWriter::consume(size_t len) { m_writer->consume(len); }

bool HttpWriter::prepare(std::string_view body) {
    return !hasError() && m_writer->prepare(body);
}

bool HttpWriter::write(std::string_view block) {
    if(!hasError()) m_writer->write(block);
    return !hasError();
}

bool HttpWriter::finish() {
    if(!hasError()) m_writer->finish();
    return !hasError();
}

bool HttpWriter::isDone() const { return !hasError() && m_writer->done(); }
bool HttpWriter::hasError() const { return m_writer->error; }

} // namespace gateway
} // namespace bronx
