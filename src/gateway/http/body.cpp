#include "body.h"
#include "net_socket.h"
#include "fiber.h"
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <climits>
#include <cctype>
#include <limits>

namespace bronx {
namespace gateway {

BodyReader::BodyReader(HttpParser::ptr parser, InBuf* buf, bronx::BxSocket* sock, bronx::Stream* stream)
    : m_parser(std::move(parser)), m_buf(buf), m_sock(sock), m_stream(stream) {}

int BodyReader::fill() {
    int n = m_buf->fill(m_sock, m_stream);
    m_ioError = n < 0 ? GetFiberErrno() : 0;
    if(n > 0 && m_onFill) m_onFill(m_buf->readable());
    return n;
}

BodyReadError BodyReader::errorCode() const {
    if(m_ioError) return BodyReadError::IO;
    switch(m_parser->error()) {
        case HttpParseError::NONE: return BodyReadError::NONE;
        case HttpParseError::BODY_TOO_LARGE: return BodyReadError::TOO_LARGE;
        case HttpParseError::RESOURCE: return BodyReadError::RESOURCE;
        default: return BodyReadError::MALFORMED;
    }
}

int BodyReader::readChunk(std::string& out) {
    char block[4096];
    while(!hasError() && !isFinished()) {
        size_t produced = 0;
        size_t used = m_parser->readBody(m_buf->peek(), m_buf->readable(),
                                         block, sizeof(block), produced);
        m_buf->consume(used);
        if(hasError()) return -1;
        if(produced) {
            out.append(block, produced);
            return static_cast<int>(produced);
        }
        if(used || isFinished()) continue;
        int n = m_sock || m_stream ? fill() : 0;
        if(n < 0) {
            if(!m_ioError) m_ioError = EIO;
            return -1;
        }
        if(n == 0) m_parser->finishInput();
    }
    return hasError() ? -1 : 0;
}

} // namespace gateway
} // namespace bronx
