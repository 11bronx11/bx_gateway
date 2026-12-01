#include "scripted_stream.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace bronx_test {

ScriptedStream::ScriptedStream(std::vector<Action> actions,
                               std::vector<unsigned char> input)
    : m_actions(std::move(actions))
    , m_input(std::move(input)) {
}

ScriptedStream::Result ScriptedStream::next(Op op) {
    if(done() || m_actions[m_next].op != op) {
        throw std::logic_error("unexpected scripted transport call");
    }
    return m_actions[m_next++].result;
}

ScriptedStream::Result ScriptedStream::read(void* buf, size_t len) {
    auto res = next(Op::Read);
    if(res.count <= 0) return res;
    const size_t count = std::min(len, static_cast<size_t>(res.count));
    if(count > m_input.size() - m_read) {
        throw std::logic_error("scripted read exceeds input");
    }
    if(count) {
        std::memcpy(buf, m_input.data() + m_read, count);
        m_read += count;
    }
    return {static_cast<int>(count)};
}

ScriptedStream::Result ScriptedStream::write(const void* buf, size_t len) {
    auto res = next(Op::Write);
    if(res.count <= 0) return res;
    const size_t count = std::min(len, static_cast<size_t>(res.count));
    if(count) {
        const auto* bytes = static_cast<const unsigned char*>(buf);
        m_sent.insert(m_sent.end(), bytes, bytes + count);
    }
    return {static_cast<int>(count)};
}

ScriptedStream::Result ScriptedStream::wait(Op op) {
    if(op != Op::WaitRead && op != Op::WaitWrite) {
        throw std::invalid_argument("invalid scripted wait direction");
    }
    return next(op);
}

}
