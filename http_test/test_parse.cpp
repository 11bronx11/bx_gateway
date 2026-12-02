#include "http_test.h"
#include "http_parse.h"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace bronx_test {

using namespace bronx::gateway;
using namespace std::string_view_literals;

static constexpr auto req = "POST /upload HTTP/1.1\r\nHost: example.test\r\n"sv;
static constexpr auto rsp = "HTTP/1.1 200 OK\r\n"sv;
static constexpr auto next_req = "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n"sv;
static constexpr auto chunked = "Transfer-Encoding: chunked\r\n\r\n"sv;

static void head(HttpParser& p, std::string_view bytes, size_t end) {
    HTTP_CHECK(p.execute(bytes.data(), bytes.size()) == end);
    HTTP_CHECK(p.isFinished());
    HTTP_CHECK(p.error() == HttpParseError::NONE);
}

static void reject(HttpParser& p, std::string_view bytes, HttpParseError error) {
    p.execute(bytes.data(), bytes.size());
    check(p.error() == error, bytes);
    HTTP_CHECK(!p.isFinished());
    HTTP_CHECK(!p.isDone());
    HTTP_CHECK(p.execute(bytes.data(), bytes.size()) == 0);
    p.finishInput();
    HTTP_CHECK(p.error() == error);
}

static void request_line() {
    using M = HttpMethod;
    for(auto [method, type] : std::initializer_list<std::pair<const char*, M>>{{"GET", M::GET}, {"POST", M::POST}, {"HEAD", M::HEAD},
            {"PUT", M::PUT}, {"DELETE", M::DELETE_}, {"OPTIONS", M::OPTIONS}, {"TRACE", M::TRACE},
            {"PATCH", M::PATCH}, {"PROPFIND", M::INVALID_METHOD}, {"get", M::INVALID_METHOD}}) {
        HttpReqParser p;
        std::string raw = std::string(method) + " /a%2Fb/%23?q=%3F&x=? HTTP/1.1\r\nHost: x\r\n\r\n";
        head(p, raw, raw.size());
        auto msg = p.getData();
        HTTP_CHECK(msg->getMethod() == type);
        HTTP_CHECK(msg->getMethodRaw() == method);
        HTTP_CHECK(msg->getPath() == "/a%2Fb/%23");
        HTTP_CHECK(msg->hasQuery() && msg->getQuery() == "q=%3F&x=?");
        HTTP_CHECK(msg->getFragment().empty());
        HTTP_CHECK(msg->getVersion() == 0x11 && !msg->isClose());
        HTTP_CHECK(p.isDone() && p.getBodyFraming() == BodyFraming::NONE);
    }
    for(auto [target, path, query] : std::initializer_list<std::tuple<const char*, const char*, bool>>{{"*", "*", false}, {"/", "/", false},
                                     {"/?", "/", true}}) {
        HttpReqParser p;
        std::string raw = std::string("OPTIONS ") + target + " HTTP/1.0\r\n\r\n";
        head(p, raw, raw.size());
        HTTP_CHECK(p.getData()->getPath() == path);
        HTTP_CHECK(p.getData()->hasQuery() == query);
        HTTP_CHECK(p.getData()->getQuery().empty());
        HTTP_CHECK(p.getData()->getVersion() == 0x10 && p.getData()->isClose());
    }
}

static void request_errors() {
    for(auto raw : {
            "GET http://x/a HTTP/1.1\r\nHost: x\r\n\r\n"sv,
            "GET * HTTP/1.1\r\nHost: x\r\n\r\n"sv,
            "GET name:443 HTTP/1.1\r\nHost: x\r\n\r\n"sv,
            "GET /a#f HTTP/1.1\r\nHost: x\r\n\r\n"sv,
            "GET / HTTP/2.0\r\nHost: x\r\n\r\n"sv,
            "GET / HTTP/1.1\r\n\r\n"sv,
            "GET / HTTP/1.1\r\nHost: \t\r\n\r\n"sv,
            "GET / HTTP/1.1\r\nHost: a, b\r\n\r\n"sv,
            "GET / HTTP/1.1\r\nHost: a b\r\n\r\n"sv,
            "GET / HTTP/1.1\r\nHost: x\r\nhost: x\r\n\r\n"sv,
            "GET / HTTP/1.1\r\nHost: x\r\nX-Fold: a\r\n\tb\r\n\r\n"sv,
            "GET / HTTP/1.1\r\nHost : x\r\n\r\n"sv,
            "GET / HTTP/1.1\r\nHost: x\r\nX: a\x01" "b\r\n\r\n"sv,
            "GE(T / HTTP/1.1\r\nHost: x\r\n\r\n"sv,
            "GET / HTTP/1.1\nHost: x\n\n"sv,
            "POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n"sv}) {
        HttpReqParser p;
        reject(p, raw, HttpParseError::MALFORMED);
    }
    HttpReqParser p;
    reject(p, "CONNECT x:443 HTTP/1.1\r\nHost: x\r\n\r\n", HttpParseError::UNSUPPORTED);
}

static void framing_errors() {
    for(auto fields : {
            "Content-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n"sv,
            "Transfer-Encoding: chunked\r\nContent-Length: 2\r\n\r\n"sv,
            "Content-Length: 2\r\nContent-Length: 3\r\n\r\n"sv,
            "Content-Length: 2, 3\r\n\r\n"sv,
            "Content-Length: 2,\r\n\r\n"sv,
            "Content-Length: -1\r\n\r\n"sv,
            "Content-Length: +1\r\n\r\n"sv,
            "Content-Length: 18446744073709551616\r\n\r\n"sv,
            "Transfer-Encoding: gzip\r\n\r\n"sv,
            "Transfer-Encoding: gzip, chunked\r\n\r\n"sv,
            "Transfer-Encoding: chunked;foo=bar\r\n\r\n"sv,
            "Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n"sv}) {
        HttpReqParser request;
        HttpRespParser response;
        reject(request, std::string(req) + std::string(fields), HttpParseError::MALFORMED);
        reject(response, std::string(rsp) + std::string(fields), HttpParseError::MALFORMED);
    }
}

static void headers() {
    auto raw = "GET / HTTP/1.1\r\nHost: x\r\nX-Forwarded-For: 192.0.2.1\r\n"
               "x-forwarded-for: 192.0.2.2\r\nX-Value: \t first \t\r\nx-value: second\r\n"
               "Connection: keep-alive\r\nconnection: CLOSE\r\n\r\n"sv;
    HttpReqParser p;
    head(p, raw, raw.size());
    auto msg = p.getData();
    HTTP_CHECK(msg->isClose());
    HTTP_CHECK(msg->hasHeader("hOSt"));
    HTTP_CHECK(msg->getHeader("mISSING", "fallback") == "fallback");
    HTTP_CHECK(msg->getHeader("x-FORWARDED-for") == "192.0.2.1, 192.0.2.2");
    HTTP_CHECK(msg->getHeader("X-VALUE") == "second");
    HTTP_CHECK(msg->getHeaderList().size() == 7);
    HTTP_CHECK(msg->getHeaderList()[3].second == "first");
    msg->setHeader("x-VALUE", "one");
    HTTP_CHECK(msg->getHeaderList().size() == 6);
    HTTP_CHECK(msg->getHeader("X-value") == "one");
    msg->delHeader("X-Value");
    HTTP_CHECK(!msg->hasHeader("x-value") && msg->getHeaderList().size() == 5);

    HttpReqParser old;
    raw = "GET / HTTP/1.0\r\nConnection: kEeP-aLiVe\r\n\r\n";
    head(old, raw, raw.size());
    HTTP_CHECK(!old.getData()->isClose());
}

static void upgrade_headers() {
    HttpReqParser p;
    auto raw = "GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\n"
               "Upgrade: WebSocket\r\nUpgrade: example\r\n\r\n"sv;
    head(p, std::string(raw) + "opaque", raw.size());
    HTTP_CHECK(p.getData()->isWebsocket());
    HTTP_CHECK(p.isDone());
    auto other = "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket-other\r\n\r\n"sv;
    HttpReqParser no_upgrade;
    head(no_upgrade, other, other.size());
    HTTP_CHECK(!no_upgrade.getData()->isWebsocket());
}

static void head_splits() {
    auto raw = "POST /x HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\nX-Value: abc\r\n\r\n"sv;
    const std::string wire = std::string(raw) + "abc" + std::string(next_req);
    for(size_t split = 0; split <= raw.size(); ++split) {
        HttpReqParser p(raw.size(), 3);
        size_t used = p.execute(wire.data(), split);
        HTTP_CHECK(used <= split);
        HTTP_CHECK(!p.hasError());
        HTTP_CHECK(p.isFinished() == (split == raw.size()));
        used += p.execute(wire.data() + used, wire.size() - used);
        HTTP_CHECK(used == raw.size());
        HTTP_CHECK(p.isFinished() && !p.isDone() && !p.hasError());
        HTTP_CHECK(p.getData()->getHeader("X-Value") == "abc");
        HTTP_CHECK(p.getBodyFraming() == BodyFraming::CONTENT_LENGTH);
        HTTP_CHECK(p.getContentLength() == 3);
        HTTP_CHECK(p.execute(wire.data() + used, wire.size() - used) == 0);
    }
    for(size_t split = 0; split <= raw.size(); ++split) {
        HttpReqParser p(raw.size() - 1, 3);
        size_t used = p.execute(wire.data(), split);
        p.execute(wire.data() + used, wire.size() - used);
        HTTP_CHECK(p.error() == HttpParseError::HEADER_TOO_LARGE);
    }
    HttpReqParser tiny(0);
    reject(tiny, raw, HttpParseError::HEADER_TOO_LARGE);
    HttpReqParser eof;
    eof.execute(raw.data(), raw.size() - 1);
    eof.finishInput();
    HTTP_CHECK(eof.error() == HttpParseError::MALFORMED);
    bool threw = false;
    try {
        HttpRespParser huge(std::numeric_limits<size_t>::max());
    } catch(const std::length_error&) {
        threw = true;
    }
    HTTP_CHECK(threw);
}

static void response_heads() {
    for(auto [line, len, skip] : std::initializer_list<std::tuple<std::string_view, size_t, bool>>{
            {"HTTP/1.1 100 Continue\r\n\r\n", 0, false},
            {"HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n", 0, false},
            {"HTTP/1.1 204 No Content\r\n\r\n", 0, false},
            {"HTTP/1.1 304 Not Modified\r\nContent-Length: 98\r\n\r\n", 98, false},
            {"HTTP/1.1 304 Not Modified\r\nTransfer-Encoding: chunked\r\n\r\n", 0, false},
            {"HTTP/1.1 200 Custom reason\r\nContent-Length: 12\r\n\r\n", 12, true},
            {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n", 0, true}}) {
        HttpRespParser p(line.size(), skip);
        auto wire = std::string(line) + "next";
        size_t used = p.execute(wire.data(), wire.size());
        HTTP_CHECK(used == line.size());
        HTTP_CHECK(p.isFinished() && p.isDone() && !p.hasError());
        HTTP_CHECK(p.getBodyFraming() == BodyFraming::NONE && p.getContentLength() == len);
        HTTP_CHECK(!p.getData()->isClose());
        HTTP_CHECK(std::string_view(wire).substr(used) == "next");
        p.finishInput();
        HTTP_CHECK(!p.hasError());
    }
    for(auto raw : {"HTTP/1.1 099 Other\r\n\r\n"sv,
                    "HTTP/1.1 100 Continue\r\nContent-Length: 0\r\n\r\n"sv,
                    "HTTP/1.1 204 No Content\r\nTransfer-Encoding: chunked\r\n\r\n"sv,
                    "HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"sv}) {
        HttpRespParser p;
        reject(p, raw, HttpParseError::MALFORMED);
    }
    HttpRespParser response;
    auto raw = "HTTP/1.0 299 Custom reason\r\nConnection: keep-alive\r\nContent-Length: 0\r\n"
               "Set-Cookie: a=1\r\nSet-Cookie: b=2\r\n\r\n"sv;
    head(response, raw, raw.size());
    auto msg = response.getData();
    HTTP_CHECK(msg->getStatus() == 299 && msg->getReason() == "Custom reason");
    HTTP_CHECK(msg->getVersion() == 0x10 && !msg->isClose());
    HTTP_CHECK(msg->getHeaderList().size() == 4);
    HTTP_CHECK(msg->getHeaderList()[2].second == "a=1");
    HTTP_CHECK(msg->getHeaderList()[3].second == "b=2");
    HTTP_CHECK(response.getBodyFraming() == BodyFraming::CONTENT_LENGTH && response.isDone());
}

static size_t read(HttpParser& p, std::string_view raw, size_t cap, std::string& body) {
    std::array<char, 4098> block;
    HTTP_CHECK(cap + 2 <= block.size());
    block[0] = block[cap + 1] = '!';
    size_t produced = 99;
    size_t n = p.readBody(raw.data(), raw.size(), block.data() + 1, cap, produced);
    HTTP_CHECK(n <= raw.size() && produced <= cap);
    HTTP_CHECK(block[0] == '!' && block[cap + 1] == '!');
    body.append(block.data() + 1, produced);
    return n;
}

static size_t pump(HttpParser& p, std::string_view raw, size_t cap, std::string& body) {
    size_t used = 0;
    while(!p.isDone() && !p.hasError()) {
        size_t n = read(p, raw.substr(used), cap, body);
        if(!n) break;
        used += n;
    }
    return used;
}

static void body_splits() {
    for(auto [fields, encoded, decoded] : std::initializer_list<
            std::tuple<std::string_view, std::string_view, std::string_view>>{
            {"Content-Length: 5\r\n\r\n"sv, "a\0bcd"sv, "a\0bcd"sv},
            {chunked, "2;foo=\"a b\"\r\na\0\r\n3\r\nbcd\r\n0;last=yes\r\nX-T: ignored\r\n\r\n"sv, "a\0bcd"sv},
            {chunked, "0\r\n\r\n"sv, ""sv}}) {
        const std::string wire = std::string(encoded) + std::string(next_req);
        auto hdr = std::string(req) + std::string(fields);
        for(size_t cap : {1u, 2u, 4096u}) {
            for(size_t split = 0; split <= encoded.size(); ++split) {
                HttpReqParser p(hdr.size(), decoded.size());
                head(p, hdr + wire, hdr.size());
                HTTP_CHECK(p.getBodyFraming() == (fields == chunked ? BodyFraming::CHUNKED :
                                                                   BodyFraming::CONTENT_LENGTH));
                std::string body;
                HTTP_CHECK(read(p, wire, 0, body) == 0 && body.empty());
                size_t used = pump(p, std::string_view(wire).substr(0, split), cap, body);
                HTTP_CHECK(!p.hasError());
                HTTP_CHECK(p.isDone() == (split == encoded.size()));
                used += pump(p, std::string_view(wire).substr(used), cap, body);
                HTTP_CHECK(p.isDone() && !p.hasError());
                HTTP_CHECK(used == encoded.size() && body == decoded);
                HTTP_CHECK(std::string_view(wire).substr(used) == next_req);
                HTTP_CHECK(!p.getData()->hasHeader("X-T"));
                HTTP_CHECK(read(p, std::string_view(wire).substr(used), cap, body) == 0);
            }
        }
    }
}

static void body_limits_and_eof() {
    auto cl = std::string(req) + "Content-Length: 3\r\n\r\n";
    HttpReqParser limited(8192, 2);
    reject(limited, cl, HttpParseError::BODY_TOO_LARGE);

    HttpReqParser empty(8192, 0);
    auto zero = std::string(req) + "Content-Length: 0\r\n\r\n";
    head(empty, zero, zero.size());
    HTTP_CHECK(empty.getBodyFraming() == BodyFraming::NONE && empty.isDone());

    auto hdr = std::string(req) + std::string(chunked);
    HttpReqParser chunks(8192, 4);
    head(chunks, hdr, hdr.size());
    std::string body;
    pump(chunks, "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n", 4096, body);
    HTTP_CHECK(body == "abc" && chunks.error() == HttpParseError::BODY_TOO_LARGE);

    for(auto [header, encoded] : std::initializer_list<std::pair<std::string_view, std::string_view>>{{cl, "ab"sv},
                                  {hdr, "2\r\na"sv}, {hdr, "1\r\na\r\n"sv},
                                  {hdr, "1\r\na\r\n0\r\nX-T: v\r\n"sv}}) {
        HttpReqParser p;
        head(p, header, header.size());
        body.clear();
        pump(p, encoded, 4096, body);
        HTTP_CHECK(!p.isDone() && !p.hasError());
        p.finishInput();
        HTTP_CHECK(!p.isDone() && p.error() == HttpParseError::MALFORMED);
        body.clear();
        HTTP_CHECK(read(p, "more\r\n", 4096, body) == 0 && body.empty());
    }
}

static void close_body() {
    for(auto payload : {""sv, "raw\0data\r\n\r\n"sv}) {
        HttpRespParser p;
        auto header = "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nContent-Encoding: gzip\r\n\r\n"sv;
        head(p, header, header.size());
        HTTP_CHECK(p.getBodyFraming() == BodyFraming::UNTIL_CLOSE && p.getData()->isClose());
        std::string body;
        HTTP_CHECK(pump(p, payload, 2, body) == payload.size());
        HTTP_CHECK(body == payload && !p.isDone() && !p.hasError());
        HTTP_CHECK(p.getData()->getHeader("Content-Encoding") == "gzip");
        p.finishInput();
        HTTP_CHECK(p.isDone() && !p.hasError());
    }
}

static void response_message_boundary() {
    auto info = "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n"sv;
    auto header = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nETag: original\r\n\r\n"sv;
    auto encoded = "2\r\nab\r\n0\r\nETag: ignored\r\n\r\n"sv;
    auto next = "HTTP/1.1 204 No Content\r\n\r\n"sv;
    auto wire = std::string(info) + std::string(header) + std::string(encoded) + std::string(next);
    std::string_view tail = wire;
    HttpRespParser interim;
    head(interim, tail, info.size());
    HTTP_CHECK(interim.isDone() && interim.getData()->getStatus() == 103);
    tail.remove_prefix(info.size());
    HttpRespParser p;
    head(p, tail, header.size());
    HTTP_CHECK(!p.isDone() && p.getBodyFraming() == BodyFraming::CHUNKED);
    tail.remove_prefix(header.size());
    std::string body;
    size_t used = pump(p, tail, 1, body);
    HTTP_CHECK(used == encoded.size() && body == "ab" && p.isDone());
    HTTP_CHECK(p.getData()->getHeader("ETag") == "original");
    HTTP_CHECK(tail.substr(used) == next);
}

static void large_response() {
    constexpr size_t length = 8 * 1024 * 1024 + 1;
    const std::string input(4096, 'd');
    auto hdr = std::string(rsp) + "Content-Length: " + std::to_string(length) + "\r\n\r\n";
    HttpRespParser p;
    head(p, hdr, hdr.size());
    HTTP_CHECK(p.getContentLength() == length);
    for(size_t left = length; left != 0;) {
        size_t n = std::min(left, input.size());
        std::string body;
        HTTP_CHECK(read(p, std::string_view(input).substr(0, n), input.size(), body) == n);
        HTTP_CHECK(body == std::string_view(input).substr(0, n) && !p.hasError());
        left -= n;
        HTTP_CHECK(p.isDone() == (left == 0));
    }
}

static void chunk_errors() {
    const auto hdr = std::string(req) + std::string(chunked);
    for(auto invalid : {"z\r\n"sv, "10000000000000000\r\n"sv, "1;=x\r\n"sv,
                        "1\r\naXX0\r\n\r\n"sv, "1\na\n0\n\n"sv,
                        "0\r\nBad Name: a\r\n\r\n"sv, "0\r\nX: a\r\n b\r\n\r\n"sv}) {
        HttpReqParser p;
        head(p, hdr, hdr.size());
        std::string body;
        pump(p, invalid, 4096, body);
        check(p.error() == HttpParseError::MALFORMED, invalid);
        HTTP_CHECK(!p.isDone());
    }
}

static void chunk_line_limit() {
    const auto hdr = std::string(req) + std::string(chunked);
    for(size_t length : {8192u, 8193u}) {
        const std::string line = "1;ext=" + std::string(length - 8, 'a') + "\r\n";
        const std::string wire = line + "x\r\n0\r\n\r\n" + std::string(next_req);
        HttpReqParser one_shot;
        head(one_shot, hdr, hdr.size());
        std::string output;
        size_t consumed = pump(one_shot, wire, 4096, output);
        if(length == 8192) {
            HTTP_CHECK(one_shot.isDone() && output == "x");
            HTTP_CHECK(std::string_view(wire).substr(consumed) == next_req);
        } else {
            HTTP_CHECK(one_shot.error() == HttpParseError::MALFORMED && output.empty());
        }
        for(bool after_chunk : {false, true}) {
            HttpReqParser p;
            head(p, hdr, hdr.size());
            std::string body;
            std::string input = after_chunk ? "1\r\ny\r\n" + wire : wire;
            size_t offset = after_chunk ? 6 : 0;
            size_t used = 0;
            for(size_t split : {1u, 4096u, 4098u, 8191u}) {
                used += pump(p, std::string_view(input).substr(used, offset + split - used),
                             4096, body);
                HTTP_CHECK(!p.hasError() && !p.isDone());
            }
            used += pump(p, std::string_view(input).substr(used), 4096, body);
            if(length == 8192) {
                HTTP_CHECK(p.isDone() && !p.hasError() && body == (after_chunk ? "yx" : "x"));
                HTTP_CHECK(std::string_view(input).substr(used) == next_req);
            } else {
                HTTP_CHECK(p.error() == HttpParseError::MALFORMED && body == (after_chunk ? "y" : ""));
            }
        }
    }
}

static void trailer_limits() {
    auto hdr = std::string(req) + "X-T: original\r\n" + std::string(chunked);
    const std::string line = "X-T: " + std::string(8185, 't') + "\r\n";
    HTTP_CHECK(line.size() == 8192);
    for(size_t fields : {31u, 32u, 33u}) {
        HttpReqParser p(hdr.size());
        head(p, hdr, hdr.size());
        std::string wire = "0\r\n";
        for(size_t i = 0; i < fields; ++i) wire += line;
        wire += "\r\n";
        std::string body;
        size_t used = pump(p, wire + std::string(next_req), 4096, body);
        HTTP_CHECK(body.empty());
        HTTP_CHECK(p.getData()->getHeader("X-T") == "original");
        if(fields <= 32) {
            HTTP_CHECK(p.isDone() && !p.hasError() && used == wire.size());
        } else {
            HTTP_CHECK(!p.isDone() && p.error() == HttpParseError::MALFORMED);
        }
    }
    HttpReqParser p;
    head(p, hdr, hdr.size());
    std::string body;
    pump(p, "0\r\n" + line.substr(0, 5) + " " + line.substr(5) + "\r\n", 4096, body);
    HTTP_CHECK(p.error() == HttpParseError::MALFORMED);
}

static void trailer_split_at_limit() {
    const auto hdr = std::string(req) + std::string(chunked);
    const std::string line = "X-T: " + std::string(8185, 't') + "\r\n";
    const std::string wire = "0\r\n" + line + "\r\n" + std::string(next_req);
    for(size_t split : {8193u, 8194u, 8195u, 8196u, 8197u}) {
        HttpReqParser p(hdr.size());
        head(p, hdr, hdr.size());
        std::string body;
        size_t used = pump(p, std::string_view(wire).substr(0, split), 4096, body);
        HTTP_CHECK(!p.hasError());
        used += pump(p, std::string_view(wire).substr(used), 4096, body);
        HTTP_CHECK(p.isDone() && !p.hasError() && used == 8197 && body.empty());
    }
}

void test_parse() {
    run("parse.request_line", request_line);
    run("parse.request_errors", request_errors);
    run("parse.framing_errors", framing_errors);
    run("parse.headers", headers);
    run("parse.upgrade_headers", upgrade_headers);
    run("parse.head_splits", head_splits);
    run("parse.response_heads", response_heads);
    run("parse.body_splits", body_splits);
    run("parse.body_limits_and_eof", body_limits_and_eof);
    run("parse.close_body", close_body);
    run("parse.response_message_boundary", response_message_boundary);
    run("parse.large_response", large_response);
    run("parse.chunk_errors", chunk_errors);
    run("parse.chunk_line_limit", chunk_line_limit);
    run("parse.trailer_limits", trailer_limits);
    run("parse.trailer_split_at_limit", trailer_split_at_limit);
}

} // namespace bronx_test
