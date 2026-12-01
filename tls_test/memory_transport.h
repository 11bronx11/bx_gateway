#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <vector>

namespace bronx_test {

// One direction. Pair two instances for duplex traffic.
class MemoryTransport {
public:
    MemoryTransport(size_t cap, size_t fragment)
        : m_buf(cap), m_fragment(fragment) {
        if(cap == 0 || fragment == 0) {
            throw std::invalid_argument("empty memory transport capacity or fragment");
        }
    }

    void pause(bool paused) { m_paused = paused; }
    void finish() { m_closed = true; }
    void flip(size_t offset) { m_flip = offset; }
    size_t queued() const { return m_end - m_begin; }
    size_t highWater() const { return m_highWater; }

    template<class From, class To>
    bool pump(From& from, To& to) {
        if(m_paused || m_eof) return false;

        bool progress = false;
        if(queued() == 0 && !m_closed) {
            m_begin = 0;
            const size_t limit = std::min(m_fragment, m_buf.size());
            m_end = from.takeOutput(m_buf.data(), limit);
            if(m_end > limit) throw std::logic_error("memory transport output overrun");
            m_highWater = std::max(m_highWater, m_end);
            if(m_flip && m_end) {
                if(*m_flip < m_end) {
                    m_buf[*m_flip] ^= 1;
                    m_flip.reset();
                } else {
                    *m_flip -= m_end;
                }
            }
            progress = m_end != 0;
        }

        const size_t len = std::min(queued(), to.inputSpace());
        if(len) {
            const size_t used = to.putInput(m_buf.data() + m_begin, len);
            if(used > len) throw std::logic_error("memory transport input overrun");
            m_begin += used;
            progress = progress || used != 0;
        }
        if(m_closed && queued() == 0) {
            to.inputEof();
            m_eof = true;
            return true;
        }
        return progress;
    }

private:
    std::vector<unsigned char> m_buf;
    size_t m_fragment;
    size_t m_begin = 0;
    size_t m_end = 0;
    size_t m_highWater = 0;
    std::optional<size_t> m_flip;
    bool m_paused = false;
    bool m_closed = false;
    bool m_eof = false;
};

}
