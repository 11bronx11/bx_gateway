#include "http_test.h"
#include "scripted_socket.h"
#include "body.h"
#include <cerrno>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace bronx_test {

using namespace bronx::gateway;
using namespace std::string_view_literals;

static constexpr auto req = "POST / HTTP/1.1\r\nHost: x\r\n"sv;
static constexpr auto rsp = "HTTP/1.1 200 OK\r\n"sv;
static constexpr auto next = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n"sv;
static constexpr auto cl = "Content-Length: 5\r\n\r\n"sv;
static constexpr auto chunked = "Transfer-Encoding: chunked\r\n\r\n"sv;

static void append(InBuf& b, std::string_view bytes) {
    b.append(bytes.data(), bytes.size());
}

static std::string_view readable(const InBuf& b) {
    return {b.peek(), b.readable()};
}

static HttpReqParser::ptr request(InBuf& b, uint64_t limit = 16 * 1024 * 1024) {
    auto p = std::make_shared<HttpReqParser>(8192, limit);
    size_t n = p->execute(b.peek(), b.readable());
    HTTP_CHECK(p->isFinished() && !p->hasError());
    b.consume(n);
    return p;
}

static HttpRespParser::ptr response(InBuf& b) {
    auto p = std::make_shared<HttpRespParser>();
    size_t n = p->execute(b.peek(), b.readable());
    HTTP_CHECK(p->isFinished() && !p->hasError());
    b.consume(n);
    return p;
}

static void buffer_cursors() {
    InBuf b(0);
    HTTP_CHECK(b.capacity() == 1 && b.readable() == 0 && !b.findHeaderEnd());
    append(b, "x");
    HTTP_CHECK(readable(b) == "x");
    b.consume(999);
    HTTP_CHECK(!b.readable());
    append(b, "123456");
    HTTP_CHECK(b.capacity() == 8);
    b.consume(5);
    append(b, "7890123");
    HTTP_CHECK(b.capacity() == 8 && readable(b) == "67890123");
    append(b, "4");
    HTTP_CHECK(b.capacity() == 16 && readable(b) == "678901234");
    b.consumeAll();
    append(b, {});
    HTTP_CHECK(!b.readable() && b.capacity() == 16);
    bool threw = false;
    try {
        b.append("z", std::numeric_limits<size_t>::max());
    } catch(const std::overflow_error&) {
        threw = true;
    }
    HTTP_CHECK(threw && !b.readable() && b.capacity() == 16);
}

static void buffer_head_end() {
    InBuf b(8);
    append(b, "discard");
    b.consumeAll();
    auto header = std::string(req) + std::string(cl);
    for(size_t i = 0; i + 1 < header.size(); ++i) {
        append(b, std::string_view(header).substr(i, 1));
        HTTP_CHECK(!b.findHeaderEnd());
    }
    append(b, std::string_view(header).substr(header.size() - 1));
    append(b, "abcde");
    append(b, next);
    HTTP_CHECK(b.findHeaderEnd() == header.size());
    b.consume(header.size() + 5);
    HTTP_CHECK(b.findHeaderEnd() == next.size() && readable(b) == next);
}

static void buffer_trim() {
    InBuf b;
    append(b, std::string(100000, 'x'));
    append(b, "tail");
    b.consume(100000);
    HTTP_CHECK(!b.trim(16, std::numeric_limits<size_t>::max()));
    HTTP_CHECK(b.trim(4096, 4096));
    HTTP_CHECK(b.capacity() == 8192 && readable(b) == "tail");
    HTTP_CHECK(!b.trim());
    b.consumeAll();
    HTTP_CHECK(b.trim(1024, 0) && b.capacity() == 1024);
}

static void buffer_fill() {
    InBuf b(4096);
    const std::string prefix = std::string(4093, 'd') + "\r\n";
    append(b, prefix);
    b.consume(4093);
    ScriptedSocket sock{{"a"}, {"bc"}, {{}, ETIMEDOUT}, {{}}};
    HTTP_CHECK(b.fill(&sock) == 1 && b.capacity() == 4096);
    HTTP_CHECK(b.fill(&sock) == 2 && readable(b) == "\r\nabc");
    HTTP_CHECK(b.fill(&sock) == -1 && errno == ETIMEDOUT && readable(b) == "\r\nabc");
    HTTP_CHECK(b.fill(&sock) == 0 && readable(b) == "\r\nabc");
    HTTP_CHECK(sock.calls() == 4);
}

static void buffered_request() {
    InBuf b;
    append(b, req);
    append(b, cl);
    append(b, "a\0bcd"sv);
    append(b, next);
    ScriptedSocket sock{};
    BodyReader body(request(b), &b, &sock);
    std::string out = "prefix:";
    HTTP_CHECK(body.readChunk(out) == 5 && out == "prefix:a\0bcd"sv);
    HTTP_CHECK(body.isFinished() && !body.hasError());
    HTTP_CHECK(body.readChunk(out) == 0 && out == "prefix:a\0bcd"sv);
    HTTP_CHECK(readable(b) == next && sock.calls() == 0);
    HTTP_CHECK(request(b)->getData()->getPath() == "/next");
    HTTP_CHECK(!b.readable());
}

static void fills_fragmented() {
    InBuf b;
    append(b, req);
    append(b, chunked);
    append(b, "2");
    const std::string end = "\n\r\n" + std::string(next);
    ScriptedSocket sock{{"\r"}, {"\na"}, {"b\r\n1\r\nc\r\n0\r\nX-T: v\r"}, {end}};
    BodyReader body(request(b), &b, &sock);
    std::vector<size_t> fills;
    body.setFillObserver([&](size_t n) {
        HTTP_CHECK(n == b.readable());
        fills.push_back(n);
    });
    std::string out;
    HTTP_CHECK(body.readChunk(out) == 1 && out == "a");
    HTTP_CHECK(sock.calls() == 2);
    HTTP_CHECK(body.readChunk(out) == 1 && out == "ab");
    HTTP_CHECK(body.readChunk(out) == 1 && out == "abc");
    HTTP_CHECK(body.readChunk(out) == 0 && out == "abc");
    HTTP_CHECK(body.isFinished() && !body.hasError());
    HTTP_CHECK(fills.size() == 4 && sock.calls() == 4 && readable(b) == next);
}

static void reader_block_limit() {
    InBuf b;
    append(b, rsp);
    append(b, "Content-Length: 9000\r\n\r\n");
    auto p = response(b);
    const std::string bytes(9000, 'x');
    ScriptedSocket sock{{bytes}};
    BodyReader body(p, &b, &sock);
    std::string out;
    HTTP_CHECK(body.readChunk(out) == 4096 && sock.calls() == 1);
    HTTP_CHECK(body.readChunk(out) == 4096 && sock.calls() == 2);
    HTTP_CHECK(body.readChunk(out) == 808 && sock.calls() == 3);
    HTTP_CHECK(body.readChunk(out) == 0 && body.isFinished());
    HTTP_CHECK(out == bytes);
}

static void reader_eof() {
    for(auto fields : {cl, chunked}) {
        InBuf b;
        append(b, req);
        append(b, fields);
        ScriptedSocket sock{{fields == cl ? "ab" : "3\r\nab"}, {{}}};
        BodyReader body(request(b), &b, &sock);
        std::string out;
        HTTP_CHECK(body.readChunk(out) == 2 && out == "ab");
        HTTP_CHECK(body.readChunk(out) < 0 && out == "ab");
        HTTP_CHECK(body.errorCode() == BodyReadError::MALFORMED && body.ioError() == 0);
        HTTP_CHECK(!body.isFinished() && body.readChunk(out) < 0 && sock.calls() == 2);
    }
    InBuf b;
    append(b, rsp);
    append(b, "\r\n");
    ScriptedSocket sock{{"a\0b"sv}, {{}}};
    BodyReader body(response(b), &b, &sock);
    std::string out;
    HTTP_CHECK(body.readChunk(out) == 3 && out == "a\0b"sv);
    HTTP_CHECK(!body.isFinished());
    HTTP_CHECK(body.readChunk(out) == 0 && body.isFinished() && !body.hasError());
    HTTP_CHECK(body.readChunk(out) == 0 && sock.calls() == 2);

    InBuf empty;
    append(empty, req);
    append(empty, "\r\n");
    ScriptedSocket unused{};
    BodyReader no_body(request(empty), &empty, &unused);
    HTTP_CHECK(no_body.readChunk(out) == 0 && unused.calls() == 0);
}

static void reader_errors() {
    for(int error : {ETIMEDOUT, ECANCELED, EIO}) {
        InBuf b;
        append(b, req);
        append(b, cl);
        ScriptedSocket sock{{"ab"}, {{}, error}};
        BodyReader body(request(b), &b, &sock);
        unsigned calls = 0;
        body.setFillObserver([&](size_t) { ++calls; });
        std::string out;
        HTTP_CHECK(body.readChunk(out) == 2 && out == "ab");
        HTTP_CHECK(body.readChunk(out) < 0 && out == "ab");
        HTTP_CHECK(body.hasError() && body.errorCode() == BodyReadError::IO);
        HTTP_CHECK(body.ioError() == error && calls == 1);
        HTTP_CHECK(body.readChunk(out) < 0 && sock.calls() == 2);
    }
    for(auto bytes : {"z\r\n"sv, "3\r\nabc\r\n0\r\n\r\n"sv}) {
        InBuf b;
        append(b, req);
        append(b, chunked);
        append(b, bytes);
        BodyReader body(request(b, 2), &b, nullptr);
        std::string out;
        HTTP_CHECK(body.readChunk(out) < 0 && out.empty());
        HTTP_CHECK(body.errorCode() == (bytes.front() == 'z' ? BodyReadError::MALFORMED :
                                                               BodyReadError::TOO_LARGE));
        HTTP_CHECK(body.ioError() == 0 && !body.isFinished());
    }
}

void test_body() {
    run("buf.cursors", buffer_cursors);
    run("buf.head_end", buffer_head_end);
    run("buf.trim", buffer_trim);
    run("buf.fill", buffer_fill);
    run("body.buffered_request", buffered_request);
    run("body.fills_fragmented", fills_fragmented);
    run("body.block_limit", reader_block_limit);
    run("body.eof", reader_eof);
    run("body.errors", reader_errors);
}

} // namespace bronx_test
