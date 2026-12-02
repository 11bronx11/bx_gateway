#include "http_test.h"
#include "http_parse.h"
#include "io.h"
#include <algorithm>
#include <array>
#include <limits>
#include <string>

namespace bronx_test {

using namespace bronx::gateway;
using namespace std::string_view_literals;

static std::string drain(HttpWriter& w, size_t cap, size_t step = std::numeric_limits<size_t>::max()) {
    std::array<char, HttpWriter::BlockSize> buf;
    HTTP_CHECK(cap <= buf.size());
    std::string wire;
    for(auto part = w.next({buf.data(), cap}); !part.empty(); part = w.next({buf.data(), cap})) {
        HTTP_CHECK(part.size() <= cap);
        auto n = std::min(part.size(), step);
        wire.append(part.substr(0, n));
        w.consume(n);
    }
    return wire;
}

static void message_names() {
    using M = HttpMethod;
    for(auto [method, name] : {std::pair{M::GET, "GET"}, std::pair{M::HEAD, "HEAD"},
            std::pair{M::POST, "POST"}, std::pair{M::PUT, "PUT"}, std::pair{M::DELETE_, "DELETE"},
            std::pair{M::OPTIONS, "OPTIONS"}, std::pair{M::PATCH, "PATCH"}, std::pair{M::TRACE, "TRACE"},
            std::pair{M::CONNECT, "CONNECT"}, std::pair{M::INVALID_METHOD, "INVALID"}}) {
        HTTP_CHECK(std::string_view(HttpMethodToString(method)) == name);
        HTTP_CHECK(StringToHttpMethod(name) == method);
    }
    for(auto [code, reason] : {std::pair{100, "Continue"}, std::pair{101, "Switching Protocols"},
            std::pair{200, "OK"}, std::pair{201, "Created"}, std::pair{204, "No Content"},
            std::pair{206, "Partial Content"}, std::pair{301, "Moved Permanently"},
            std::pair{302, "Found"}, std::pair{304, "Not Modified"}, std::pair{307, "Temporary Redirect"},
            std::pair{308, "Permanent Redirect"}, std::pair{400, "Bad Request"},
            std::pair{401, "Unauthorized"}, std::pair{403, "Forbidden"}, std::pair{404, "Not Found"},
            std::pair{405, "Method Not Allowed"}, std::pair{408, "Request Timeout"},
            std::pair{413, "Payload Too Large"}, std::pair{414, "URI Too Long"},
            std::pair{417, "Expectation Failed"}, std::pair{429, "Too Many Requests"},
            std::pair{431, "Request Header Fields Too Large"}, std::pair{499, "Unknown"},
            std::pair{500, "Internal Server Error"}, std::pair{501, "Not Implemented"},
            std::pair{502, "Bad Gateway"}, std::pair{503, "Service Unavailable"},
            std::pair{504, "Gateway Timeout"}}) {
        GwResponse msg;
        msg.setStatus(code);
        HTTP_CHECK(std::string_view(HttpStatusReason(code)) == reason);
        HTTP_CHECK(msg.dumpHead() == "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\n\r\n");
    }
}

static void request_head() {
    GwRequest req;
    req.setVersion(0x10);
    req.setMethodRaw("PROPFIND");
    req.setPath("/a%2Fb/%23");
    req.setQuery("", true);
    req.setHeader("Host", "example.test");
    req.setHeader("x-Value", "one");
    req.addHeader("X-Value", "two");
    std::string expected = "PROPFIND /a%2Fb/%23? HTTP/1.0\r\nHost: example.test\r\n"
                           "x-Value: one\r\nX-Value: two\r\n\r\n";
    HTTP_CHECK(req.dumpHead() == expected);
    for(size_t cap : {1u, 2u, 4096u}) {
        HttpWriter w(req, true);
        HTTP_CHECK(w.next({}).empty() && !w.isDone() && !w.hasError());
        HTTP_CHECK(drain(w, cap, 3) == expected);
        HTTP_CHECK(w.isDone() && !w.hasError());
        HTTP_CHECK(drain(w, cap).empty());
    }

    GwRequest mapped;
    mapped.setMethod(HttpMethod::OPTIONS);
    mapped.setPath("*");
    mapped.getHeaders()["Host"] = "example.test";
    HTTP_CHECK(mapped.dumpHead() == "OPTIONS * HTTP/1.1\r\nHost: example.test\r\n\r\n");
}

static void long_head() {
    GwResponse msg;
    msg.setStatus(299);
    msg.setReason("Custom reason");
    msg.setHeader("X-Long", std::string(9000, 'x'));
    msg.addHeader("Set-Cookie", "a=1");
    msg.addHeader("Set-Cookie", "b=2");
    const std::string expected = "HTTP/1.1 299 Custom reason\r\nX-Long: " + std::string(9000, 'x') +
                                 "\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\n\r\n";
    HTTP_CHECK(msg.dumpHead() == expected);
    HttpWriter w(msg, true);
    HTTP_CHECK(drain(w, 4096, 307) == expected);
    HTTP_CHECK(w.isDone());
}

static void vary() {
    GwResponse msg;
    msg.addHeader("Vary", "Accept-Encoding");
    msg.addHeader("vary", "User-Agent");
    msg.setHeader("Vary", "Origin");
    msg.setHeader("vary", "origin");
    HTTP_CHECK(msg.getHeader("Vary") == "Accept-Encoding, User-Agent, Origin");
    HTTP_CHECK(msg.getHeaderList().size() == 1);
    auto wire = msg.dumpHead();
    HTTP_CHECK(wire.find(": Accept-Encoding, User-Agent, Origin\r\n") != wire.npos);
    msg.delHeader("VARY");
    HTTP_CHECK(!msg.hasHeader("Vary") && msg.getHeaderList().empty());
}

static void lengths() {
    constexpr auto hdr = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n"sv;
    for(auto fields : {"Content-Length: 3\r\nContent-Length: 03\r\n\r\n"sv,
                       "Content-Length: 03, 3\r\n\r\n"sv}) {
        auto raw = std::string("HTTP/1.1 200 OK\r\n") + std::string(fields);
        HttpRespParser p;
        HTTP_CHECK(p.execute(raw.data(), raw.size()) == raw.size());
        HTTP_CHECK(p.isFinished() && !p.hasError() && p.getContentLength() == 3);
        HTTP_CHECK(p.getData()->dumpHead() == hdr);
    }
    for(auto body : {""sv, "ab"sv, "abcd"sv}) {
        GwResponse msg;
        msg.setHeader("Content-Length", "3");
        HttpWriter w(msg);
        HTTP_CHECK(!w.prepare(body) && w.hasError() && !w.isDone());
        HTTP_CHECK(drain(w, 4096).empty());
    }
}

static void request_body() {
    for(bool chunked : {false, true}) {
        GwRequest msg;
        msg.setMethod(HttpMethod::POST);
        msg.setPath("/upload");
        msg.setHeader("Host", "example.test");
        if(chunked) msg.setHeader("Transfer-Encoding", "chunked");
        else msg.setHeader("Content-Length", "3");
        HttpWriter w(msg);
        HTTP_CHECK(w.prepare("a\0b"sv));
        auto bytes = chunked ? "3\r\na\0b\r\n0\r\n\r\n"sv : "a\0b"sv;
        HTTP_CHECK(drain(w, 2, 1) == msg.dumpHead() + std::string(bytes));
        HTTP_CHECK(w.isDone() && !w.hasError());
    }
    GwRequest msg;
    msg.setPath("/");
    msg.setHeader("Host", "example.test");
    HttpWriter w(msg);
    HTTP_CHECK(w.prepare(""));
    HTTP_CHECK(drain(w, 1) == msg.dumpHead() && w.isDone());
}

static void no_body() {
    for(int status : {100, 101, 204, 304}) {
        GwResponse msg;
        msg.setStatus(status);
        if(status == 304) msg.setHeader("Content-Length", "99");
        HttpWriter w(msg);
        HTTP_CHECK(!w.prepare("ignore"));
        auto wire = drain(w, 4, 1);
        HTTP_CHECK(wire == msg.dumpHead());
        HTTP_CHECK(wire == std::string("HTTP/1.1 ") + std::to_string(status) + " " +
                   HttpStatusReason(status) + (status == 304 ? "\r\nContent-Length: 99" : "") + "\r\n\r\n");
        HTTP_CHECK(w.isDone() && w.finish() && !w.hasError());
    }
    for(auto [key, val] : {std::pair{"Content-Length", "10"}, std::pair{"Transfer-Encoding", "chunked"}}) {
        GwResponse msg;
        msg.setHeader(key, val);
        auto expected = msg.dumpHead();
        HTTP_CHECK(!expected.empty());
        HttpWriter w(msg, true);
        std::string wire;
        auto send = [&](const char* data, size_t len) {
            wire.append(data, len);
            return static_cast<int>(len);
        };
        HTTP_CHECK(SendHttpResponse(w, "ignore", send) == static_cast<int>(expected.size()));
        HTTP_CHECK(w.isDone() && wire == expected);
    }
}

static void invalid_head() {
    const auto rejects = [](auto& msg) {
        HttpWriter w(msg);
        HTTP_CHECK(w.hasError() && !w.isDone());
        HTTP_CHECK(drain(w, 4096).empty() && msg.dumpHead().empty());
        HTTP_CHECK(!w.prepare("") && !w.write("") && !w.finish());
    };
    for(auto [name, value] : {
            std::pair{"Bad Name"sv, "x"sv}, std::pair{""sv, "x"sv},
            std::pair{"Bad\0Name"sv, "x"sv}, std::pair{"X"sv, "a\r\nb"sv},
            std::pair{"X"sv, "a\0b"sv}, std::pair{"X"sv, "a\x7f"sv},
            std::pair{"Content-Length"sv, "x"sv}, std::pair{"Content-Length"sv, "+3"sv},
            std::pair{"Content-Length"sv, "2, 3"sv},
            std::pair{"Content-Length"sv, "3,"sv}, std::pair{"Content-Length"sv, ",3"sv},
            std::pair{"Content-Length"sv, "3,,3"sv}, std::pair{"Content-Length"sv, ""sv},
            std::pair{"Content-Length"sv, "18446744073709551616"sv},
            std::pair{"Transfer-Encoding"sv, "gzip, chunked"sv},
            std::pair{"Transfer-Encoding"sv, "chunked;a=b"sv}}) {
        GwResponse msg;
        msg.setHeader(std::string(name), std::string(value));
        rejects(msg);
    }
    for(int status : {99, 1000}) {
        GwResponse msg;
        msg.setStatus(status);
        rejects(msg);
    }
    GwResponse reason;
    reason.setReason("a\rb");
    rejects(reason);
    GwResponse version;
    version.setVersion(0x20);
    rejects(version);
    GwResponse conflict;
    conflict.setHeader("Transfer-Encoding", "chunked");
    conflict.setHeader("Content-Length", "2");
    rejects(conflict);
    for(int status : {100, 101, 204}) {
        GwResponse msg;
        msg.setStatus(status);
        msg.setHeader("Content-Length", "0");
        rejects(msg);
        msg.delHeader("Content-Length");
        msg.setHeader("Transfer-Encoding", "chunked");
        rejects(msg);
    }
    GwResponse old;
    old.setVersion(0x10);
    old.setHeader("Transfer-Encoding", "chunked");
    rejects(old);
    for(auto target : {""sv, "/a b"sv, "/a#b"sv, "/a\0b"sv, "/a\r\nb"sv}) {
        GwRequest msg;
        msg.setPath(std::string(target));
        rejects(msg);
    }
    GwRequest method;
    method.setPath("/");
    method.setMethodRaw("GE T");
    rejects(method);
}

static void full_response() {
    for(size_t size : {0u, 1u, 4095u, 4096u, 4097u, 8193u}) {
        std::string body(size, 'b');
        if(size > 0) body.back() = '\0';
        GwResponse msg;
        msg.setHeader("Content-Length", std::to_string(size));
        std::string expected = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(size) + "\r\n\r\n" + body;
        HttpWriter w(msg);
        std::string wire;
        auto send = [&](const char* data, size_t len) {
            HTTP_CHECK(len && len <= HttpWriter::BlockSize);
            size_t n = std::min(len, size_t(113));
            wire.append(data, n);
            return static_cast<int>(n);
        };
        int sent = SendHttpResponse(w, body, send);
        HTTP_CHECK(sent == static_cast<int>(wire.size()));
        HTTP_CHECK(w.isDone() && !w.hasError() && wire == expected);
    }
}

static void full_chunked() {
    for(auto payload : {""sv, "a\0b"sv}) {
        GwResponse msg;
        msg.setHeader("Transfer-Encoding", "ChUnKeD");
        HttpWriter w(msg);
        HTTP_CHECK(w.prepare(payload));
        auto wire = drain(w, 3, 1);
        HTTP_CHECK(wire == msg.dumpHead() + (payload.empty() ? "" : "3\r\n" + std::string(payload) + "\r\n") +
                   "0\r\n\r\n");
        HTTP_CHECK(w.isDone() && !w.hasError());
        HTTP_CHECK(w.finish() && drain(w, 3).empty());
    }
}

static void stream_body() {
    for(int framing : {0, 1, 2}) {
        GwResponse msg;
        if(framing == 0) {
            msg.setVersion(0x10);
            msg.setHeader("Connection", "close");
        }
        if(framing == 1) msg.setHeader("Content-Length", "5");
        if(framing == 2) msg.setHeader("Transfer-Encoding", "chunked");
        HttpWriter w(msg);
        HTTP_CHECK(drain(w, 7, 2) == msg.dumpHead());
        HTTP_CHECK(!w.isDone() && !w.hasError());
        HTTP_CHECK(w.write("") && drain(w, 7).empty());
        HTTP_CHECK(w.write("ab"));
        HTTP_CHECK(drain(w, 3, 1) == (framing == 2 ? "2\r\nab\r\n" : "ab"));
        HTTP_CHECK(w.write("cde"));
        HTTP_CHECK(drain(w, 3, 1) == (framing == 2 ? "3\r\ncde\r\n" : "cde"));
        HTTP_CHECK(w.finish() && w.finish());
        HTTP_CHECK(drain(w, 3, 1) == (framing == 2 ? "0\r\n\r\n" : ""));
        HTTP_CHECK(w.isDone() && !w.hasError());
    }
}

static void consume_block() {
    std::array<char, 128> buf;
    for(auto fields : {std::pair{"Content-Length", "5"}, std::pair{"Transfer-Encoding", "chunked"}}) {
        GwResponse msg;
        msg.setHeader(fields.first, fields.second);
        HttpWriter w(msg);
        auto header = w.next(buf);
        HTTP_CHECK(header == msg.dumpHead());
        w.consume(header.size());
        HTTP_CHECK(w.write("ab"));
        auto block = w.next(buf);
        bool chunk = std::string_view(fields.first) == "Transfer-Encoding";
        HTTP_CHECK(block == (chunk ? "2\r\nab\r\n" : "ab"));
        w.consume(block.size());
        HTTP_CHECK(w.write("cde"));
        block = w.next(buf);
        HTTP_CHECK(block == (chunk ? "3\r\ncde\r\n" : "cde"));
        w.consume(block.size());
        HTTP_CHECK(w.finish());
        HTTP_CHECK(drain(w, 2) == (chunk ? "0\r\n\r\n" : ""));
        HTTP_CHECK(w.isDone());
    }
}

static void writer_errors() {
    GwRequest req;
    req.setPath("/");
    req.setHeader("Host", "example.test");
    HttpWriter missing_length(req);
    HTTP_CHECK(!missing_length.prepare("x") && missing_length.hasError());

    GwResponse msg;
    msg.setHeader("Content-Length", "3");
    HttpWriter early(msg);
    HTTP_CHECK(!early.write("abc") && early.hasError());
    HttpWriter early_finish(msg);
    HTTP_CHECK(!early_finish.finish() && early_finish.hasError());

    HttpWriter over(msg);
    HTTP_CHECK(drain(over, 4096) == msg.dumpHead());
    HTTP_CHECK(!over.write("abcd") && over.hasError());
    HttpWriter short_body(msg);
    HTTP_CHECK(drain(short_body, 4096) == msg.dumpHead());
    HTTP_CHECK(short_body.write("ab"));
    HTTP_CHECK(drain(short_body, 4096) == "ab");
    HTTP_CHECK(!short_body.finish() && short_body.hasError());

    HttpWriter consume(msg);
    std::array<char, 4> buf;
    HTTP_CHECK(consume.next(buf).size() == buf.size());
    consume.consume(buf.size() + 1);
    HTTP_CHECK(consume.hasError() && drain(consume, 4096).empty());

    GwResponse chunked;
    chunked.setHeader("Transfer-Encoding", "chunked");
    HttpWriter pending(chunked);
    HTTP_CHECK(drain(pending, 4096) == chunked.dumpHead());
    HTTP_CHECK(pending.write("first"));
    HTTP_CHECK(!pending.next(buf).empty());
    pending.consume(1);
    HTTP_CHECK(!pending.write("second") && pending.hasError());

    HttpWriter partial(chunked);
    HTTP_CHECK(drain(partial, 4096) == chunked.dumpHead());
    HTTP_CHECK(partial.write("first"));
    auto part = partial.next(buf);
    HTTP_CHECK(part.size() == buf.size());
    partial.consume(part.size());
    HTTP_CHECK(!partial.finish() && partial.hasError());

    HttpWriter oversized(chunked);
    HTTP_CHECK(drain(oversized, 4096) == chunked.dumpHead());
    HTTP_CHECK(!oversized.write(std::string(HttpWriter::BlockSize + 1, 'x')) && oversized.hasError());
}

static void send_error() {
    GwResponse msg;
    msg.setHeader("Content-Length", "3");
    for(int result : {-1, 0, 100000}) {
        HttpWriter w(msg);
        unsigned calls = 0;
        std::string wire;
        auto send = [&](const char* data, size_t len) {
            if(++calls > 1) return result;
            HTTP_CHECK(len >= 2);
            wire.append(data, 2);
            return 2;
        };
        HTTP_CHECK(SendHttpResponse(w, "abc", send) == -1);
        HTTP_CHECK(!w.isDone() && calls == 2 && wire == "HT");
        auto capture = [&](const char* data, size_t len) {
            wire.append(data, len);
            return static_cast<int>(len);
        };
        HTTP_CHECK(SendHttp(w, capture) > 0);
        HTTP_CHECK(w.isDone() && wire == msg.dumpHead() + "abc");
    }
}

void test_write() {
    run("message.names", message_names);
    run("write.request_head", request_head);
    run("write.long_head", long_head);
    run("write.vary", vary);
    run("write.lengths", lengths);
    run("write.request_body", request_body);
    run("write.no_body", no_body);
    run("write.invalid_head", invalid_head);
    run("write.full_response", full_response);
    run("write.full_chunked", full_chunked);
    run("write.stream_body", stream_body);
    run("write.consume_block", consume_block);
    run("write.writer_errors", writer_errors);
    run("write.send_error", send_error);
}

} // namespace bronx_test
