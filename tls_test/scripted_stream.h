#pragma once

#include <cstddef>
#include <span>
#include <vector>

namespace bronx_test {

class ScriptedStream {
public:
    enum class Op { Read, Write, WaitRead, WaitWrite };

    struct Result {
        int count;
        int error = 0;
    };

    struct Action {
        Op op;
        Result result;
    };

    explicit ScriptedStream(std::vector<Action> actions,
                            std::vector<unsigned char> input = {});
    Result read(void* buf, size_t len);
    Result write(const void* buf, size_t len);
    Result wait(Op op);
    bool done() const { return m_next == m_actions.size(); }
    std::span<const unsigned char> sent() const { return m_sent; }

private:
    Result next(Op op);

    std::vector<Action> m_actions;
    std::vector<unsigned char> m_input;
    std::vector<unsigned char> m_sent;
    size_t m_next = 0;
    size_t m_read = 0;
};

}
