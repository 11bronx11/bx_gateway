#pragma once

#include "net_socket.h"
#include <deque>
#include <initializer_list>
#include <string_view>

namespace bronx_test {

class ScriptedSocket : public bronx::BxSocket {
public:
    struct Step {
        std::string_view bytes;
        int error = 0;
    };

    ScriptedSocket(std::initializer_list<Step> steps);
    int read(void* out, size_t len);
    size_t calls() const { return m_calls; }

private:
    std::deque<Step> m_steps;
    size_t m_calls = 0;
};

} // namespace bronx_test
