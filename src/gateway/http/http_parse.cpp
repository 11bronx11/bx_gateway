#include "http_parse.h"
#include "str.h"
#include <boost/beast/http/parser.hpp>
#include <boost/beast/http/buffer_body.hpp>
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>

static_assert(BOOST_VERSION == 109200, "Bronx requires Boost 1.92.0");

namespace bronx {
namespace gateway {

namespace http = boost::beast::http;
using boost::beast::error_code;
using boost::beast::string_view;

namespace {
constexpr size_t kMaxChunkLine = 8192;
constexpr size_t kMaxTrailerLine = 8192;
constexpr size_t kMaxTrailerFields = 32;
constexpr size_t kMaxTrailer = kMaxTrailerLine * kMaxTrailerFields + 2;

static bool has_fold(std::string_view raw) {
    size_t pos = 0;
    while((pos = raw.find("\r\n", pos)) != std::string_view::npos) {
        pos += 2;
        if(pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t')) return true;
    }
    return false;
}
}

struct HttpParser::Impl {
    template<bool Request> struct Parser;
    virtual ~Impl() = default;
    virtual size_t execute(const char* data, size_t len) = 0;
    virtual size_t readBody(const char* data, size_t len, char* out,
                            size_t cap, size_t& produced) = 0;
    virtual void finishInput() = 0;
    virtual bool done() const = 0;

    HttpParseError error = HttpParseError::NONE;
    BodyFraming framing = BodyFraming::NONE;
    uint64_t contentLength = 0;
    bool finished = false;
};

template<bool Request>
struct HttpParser::Impl::Parser : Impl, http::parser<Request, http::buffer_body> {
    using Msg = std::conditional_t<Request, GwRequest, GwResponse>;
    using Base = http::parser<Request, http::buffer_body>;

    Parser(size_t maxHead, boost::optional<uint64_t> maxBody, bool head)
        : m_maxHead(maxHead), m_skipBody(head) {
        if(maxHead > std::numeric_limits<uint32_t>::max() - kMaxTrailer - 2) {
            throw std::length_error("HTTP header limit");
        }
        this->header_limit(static_cast<uint32_t>(maxHead + kMaxTrailer));
        this->body_limit(maxBody);
        this->skip(head);
    }

    size_t execute(const char* data, size_t len) override {
        if(finished || error != HttpParseError::NONE || !len) return 0;
        size_t used = 0;
        try {
            size_t budget = m_maxHead - m_headBytes;
            error_code ec;
            used = this->put(boost::asio::buffer(data, std::min(len, budget)), ec);
            m_headBytes += used;
            if(has_fold({data, used})) {
                error = HttpParseError::MALFORMED;
            } else if(ec == http::error::need_more && len >= budget) {
                error = HttpParseError::HEADER_TOO_LARGE;
            } else {
                set_error(ec, true);
            }
            if(error == HttpParseError::NONE && this->is_header_done()) {
                materialize();
                finished = error == HttpParseError::NONE;
            }
        } catch(const std::exception&) {
            error = HttpParseError::RESOURCE;
        }
        return used;
    }

    size_t readBody(const char* data, size_t len, char* out,
                    size_t cap, size_t& produced) override {
        produced = 0;
        if(!finished || error != HttpParseError::NONE || done() || !len || !cap) return 0;
        if(framing == BodyFraming::CHUNKED && (m_chunk == Chunk::FIRST || m_chunk == Chunk::NEXT)
            && !chunk_line_ready({data, len})) return 0;
        size_t used = 0;
        try {
            auto& body = this->get().body();
            body.data = out;
            body.size = cap;
            bool trailer = m_chunk == Chunk::TRAILER;
            error_code ec;
            used = this->put(boost::asio::buffer(data, len), ec);
            produced = cap - body.size;
            body.data = nullptr;
            set_error(ec, false);
            if(m_chunk == Chunk::TRAILER && error == HttpParseError::NONE) {
                std::string_view raw(data, used);
                if(!trailer) {
                    // Beast has consumed the final chunk line, including the previous chunk's CRLF.
                    if(raw.starts_with("\r\n")) raw.remove_prefix(2);
                    size_t end = raw.find("\r\n");
                    if(end == raw.npos) {
                        error = HttpParseError::MALFORMED;
                        return used;
                    }
                    raw.remove_prefix(end + 2);
                }
                check_trailer(raw, {data + used, len - used});
            }
            if(!used && !produced && !ec && !done()) error = HttpParseError::MALFORMED;
        } catch(const std::exception&) {
            this->get().body().data = nullptr;
            error = HttpParseError::RESOURCE;
        }
        return used;
    }

    void finishInput() override {
        if(error != HttpParseError::NONE || done()) return;
        if(!finished) {
            error = HttpParseError::MALFORMED;
            return;
        }
        error_code ec;
        this->put_eof(ec);
        set_error(ec, false);
    }

    bool done() const override {
        return error == HttpParseError::NONE && this->is_done();
    }

    std::shared_ptr<Msg> msg = std::make_shared<Msg>();

private:
    enum class Chunk { FIRST, DATA, NEXT, TRAILER };

    void on_field_impl(http::field name, string_view key, string_view value,
                       error_code& ec) override {
        if(name == http::field::transfer_encoding
            && (m_hasTe || !boost::beast::iequals(value, "chunked"))) {
            ec = http::error::bad_transfer_encoding;
            return;
        }
        if(name == http::field::transfer_encoding) m_hasTe = true;
        if constexpr(Request) {
            if(name == http::field::host
                && (++m_hosts != 1 || value.empty() || value.find_first_of(" \t,") != value.npos)) {
                ec = http::error::bad_value;
                return;
            }
        }
        if(name == http::field::connection) {
            for(auto token : http::opt_token_list(value)) {
                if(boost::beast::iequals(token, "close")) m_close = true;
                if(boost::beast::iequals(token, "keep-alive")) m_keepAlive = true;
            }
        }
        msg->addHeader(std::string(key), std::string(value));
    }

    void on_trailer_field_impl(http::field, string_view, string_view, error_code& ec) override {
        if(++m_trailerFields > kMaxTrailerFields) ec = http::error::header_limit;
    }

    void on_chunk_header_impl(uint64_t size, string_view, error_code&) override {
        m_chunk = size == 0 ? Chunk::TRAILER : Chunk::DATA;
    }

    size_t on_chunk_body_impl(uint64_t remaining, string_view data, error_code& ec) override {
        auto& parsed = this->get();
        http::buffer_body::reader reader(parsed.base(), parsed.body());
        size_t used = reader.put(boost::asio::buffer(data.data(), data.size()), ec);
        if(used == remaining) m_chunk = Chunk::NEXT;
        return used;
    }

    // Beast 1.92 在分段输入时会重复计入已扫描字节。先定位长度行，再由 Beast 解析。
    bool chunk_line_ready(std::string_view raw) {
        if(m_chunk == Chunk::NEXT) {
            if(raw.front() != '\r' || (raw.size() >= 2 && raw[1] != '\n')) {
                error = HttpParseError::MALFORMED;
                return false;
            }
            if(raw.size() < 2) return false;
            raw.remove_prefix(2);
        }
        auto line = raw.substr(0, kMaxChunkLine);
        size_t end = line.find_first_of("\r\n", m_chunkScan);
        if(end == line.npos) {
            m_chunkScan = line.size();
        } else if(line[end] == '\r') {
            if(end + 1 == line.size()) {
                m_chunkScan = end;
            } else if(line[end + 1] == '\n') {
                m_chunkScan = 0;
                return true;
            } else {
                error = HttpParseError::MALFORMED;
            }
        } else {
            error = HttpParseError::MALFORMED;
        }
        if(raw.size() >= kMaxChunkLine) error = HttpParseError::MALFORMED;
        return false;
    }

    void check_trailer(std::string_view raw, std::string_view pending) {
        m_trailerBytes += raw.size();
        while(!raw.empty()) {
            size_t end = raw.find("\r\n");
            if(end == raw.npos || end + 2 > kMaxTrailerLine
                || raw.front() == ' ' || raw.front() == '\t') {
                error = HttpParseError::MALFORMED;
                return;
            }
            raw.remove_prefix(end + 2);
        }
        if(m_trailerBytes > kMaxTrailer || (!done() &&
           (pending.size() > kMaxTrailerLine || pending.size() >= kMaxTrailer - m_trailerBytes))) {
            error = HttpParseError::MALFORMED;
        }
    }

    void set_error(const error_code& ec, bool head) {
        if(!ec || ec == http::error::need_more || ec == http::error::need_buffer) return;
        if(ec == http::error::body_limit) error = HttpParseError::BODY_TOO_LARGE;
        else if(head && ec == http::error::header_limit) error = HttpParseError::HEADER_TOO_LARGE;
        else error = HttpParseError::MALFORMED;
    }

    void materialize() {
        const auto& parsed = this->get();
        if(parsed.version() != 10 && parsed.version() != 11) {
            error = HttpParseError::MALFORMED;
            return;
        }
        if(parsed.version() == 10 && m_hasTe) {
            error = HttpParseError::MALFORMED;
            return;
        }
        msg->setVersion(parsed.version() == 10 ? 0x10 : 0x11);
        msg->setClose(m_close || this->need_eof() || (parsed.version() == 10 && !m_keepAlive));
        auto length = this->content_length();
        contentLength = length.value_or(0);
        if constexpr(Request) {
            std::string method(parsed.method_string());
            auto target = parsed.target();
            msg->setMethod(StringToHttpMethod(method));
            msg->setMethodRaw(method);
            if((parsed.version() == 11 && m_hosts != 1) || target.empty()
                || target.find('#') != target.npos) {
                error = HttpParseError::MALFORMED;
                return;
            }
            if(msg->getMethod() == HttpMethod::CONNECT) {
                error = HttpParseError::UNSUPPORTED;
                return;
            }
            if(target.front() != '/' && !(target == "*" && msg->getMethod() == HttpMethod::OPTIONS)) {
                error = HttpParseError::MALFORMED;
                return;
            }
            size_t query = target.find('?');
            msg->setPath(std::string(target.substr(0, query)));
            if(query != target.npos) msg->setQuery(std::string(target.substr(query + 1)), true);
            if(msg->hasHeader("Upgrade")) {
                msg->setWebsocket(hdr_has_token(join_hdr_vals(msg->getHeaderList(), "Upgrade"),
                                                "websocket"));
            }
        } else {
            msg->setStatus(parsed.result_int());
            msg->setReason(std::string(parsed.reason()));
            int status = msg->getStatus();
            if(status < 100) {
                error = HttpParseError::MALFORMED;
                return;
            }
            if((status < 200 || status == 204) && (length || m_hasTe)) {
                error = HttpParseError::MALFORMED;
                return;
            }
            if(status < 200 || status == 204 || status == 304 || m_skipBody) return;
        }
        if(this->chunked()) framing = BodyFraming::CHUNKED;
        else if(length && (!Request || contentLength != 0)) framing = BodyFraming::CONTENT_LENGTH;
        else if(this->need_eof()) framing = BodyFraming::UNTIL_CLOSE;
    }

    size_t m_maxHead;
    bool m_skipBody;
    size_t m_headBytes = 0;
    size_t m_trailerBytes = 0;
    size_t m_trailerFields = 0;
    size_t m_chunkScan = 0;
    unsigned m_hosts = 0;
    bool m_hasTe = false;
    bool m_close = false;
    bool m_keepAlive = false;
    Chunk m_chunk = Chunk::FIRST;
};

HttpParser::HttpParser(std::unique_ptr<Impl> parser) : m_parser(std::move(parser)) {}
HttpParser::~HttpParser() = default;

size_t HttpParser::execute(const char* data, size_t len) {
    return m_parser->execute(data, len);
}
bool HttpParser::isFinished() const { return m_parser->finished; }
bool HttpParser::isDone() const { return m_parser->done(); }
HttpParseError HttpParser::error() const { return m_parser->error; }
BodyFraming HttpParser::getBodyFraming() const { return m_parser->framing; }
uint64_t HttpParser::getContentLength() const { return m_parser->contentLength; }

size_t HttpParser::readBody(const char* data, size_t len, char* out, size_t cap, size_t& produced) {
    return m_parser->readBody(data, len, out, cap, produced);
}
void HttpParser::finishInput() { m_parser->finishInput(); }

HttpReqParser::HttpReqParser(size_t maxHead, uint64_t maxBody)
    : HttpParser(std::make_unique<Impl::Parser<true>>(maxHead, maxBody, false)) {}
HttpRespParser::HttpRespParser(size_t maxHead, bool head)
    : HttpParser(std::make_unique<Impl::Parser<false>>(maxHead, boost::none, head)) {}

GwRequest::ptr HttpReqParser::getData() const {
    return static_cast<const Impl::Parser<true>&>(*m_parser).msg;
}
GwResponse::ptr HttpRespParser::getData() const {
    return static_cast<const Impl::Parser<false>&>(*m_parser).msg;
}

} // namespace gateway
} // namespace bronx
