#pragma once

#include <chrono>
#include <cstddef>
#include <stdexcept>
#include <string>

namespace bronx_test {

struct TlsRound {
    bool progress = false;
    bool done = false;
};

template<class Step>
void drive_tls(const std::string& phase, Step step, size_t limit = 500000) {
    using Clock = std::chrono::steady_clock;
    const auto due = Clock::now() + std::chrono::seconds(5);
    size_t idle = 0;
    for(size_t round = 0; round < limit && Clock::now() < due; ++round) {
        const auto out = step();
        if(out.done) return;
        idle = out.progress ? 0 : idle + 1;
        if(idle == 3) {
            throw std::runtime_error(phase + " stalled at round " + std::to_string(round));
        }
    }
    throw std::runtime_error(phase + " exceeded its round or time limit");
}

}
