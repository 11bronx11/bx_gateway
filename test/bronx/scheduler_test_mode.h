#pragma once

#include "exec.h"
#include <cstdlib>
#include <string_view>

namespace bronx_test {
inline bronx::BxScheduler::Mode schedulerMode() {
#ifdef BRONX_TEST_STEAL
    return bronx::BxScheduler::Mode::WorkStealing;
#else
    const char* mode = std::getenv("BRONX_TEST_SCHEDULER");
    return mode && std::string_view(mode) == "steal"
        ? bronx::BxScheduler::Mode::WorkStealing
        : bronx::BxScheduler::Mode::SharedFifo;
#endif
}
}
