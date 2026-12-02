#include "scripted_socket.h"
#include "fiber.h"
#include "http_test.h"
#include <algorithm>
#include <cerrno>
#include <cstring>

namespace bronx {

// This target links only the socket operations used by the HTTP reader.
BxSocket::BxSocket(int family, int type, int protocol)
    : sock_(-1), family_(family), type_(type), protocol_(protocol), isConnected_(true) {}
BxSocket::~BxSocket() = default;

int BxSocket::recv(void* out, size_t len, int flags) {
    HTTP_CHECK(flags == 0);
    return static_cast<bronx_test::ScriptedSocket*>(this)->read(out, len);
}

int GetFiberErrno() noexcept { return errno; }

} // namespace bronx

namespace bronx_test {

ScriptedSocket::ScriptedSocket(std::initializer_list<Step> steps)
    : BxSocket(Unix, TCP), m_steps(steps) {}

int ScriptedSocket::read(void* out, size_t len) {
    ++m_calls;
    HTTP_CHECK(!m_steps.empty());
    HTTP_CHECK(len > 0);
    auto& step = m_steps.front();
    if(step.bytes.empty()) {
        errno = step.error;
        m_steps.pop_front();
        return errno ? -1 : 0;
    }
    size_t n = std::min(len, step.bytes.size());
    std::memcpy(out, step.bytes.data(), n);
    step.bytes.remove_prefix(n);
    if(step.bytes.empty()) m_steps.pop_front();
    return static_cast<int>(n);
}

} // namespace bronx_test
