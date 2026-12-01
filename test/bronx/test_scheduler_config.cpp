#include "config.h"
#include "reactor.h"
#include "stack_test_util.h"
#include "test_util.h"
#include "util.h"

#include <atomic>
#include <chrono>
#include <thread>

namespace {
void test_config() {
    TEST_CHECK(!bronx::BxConfig::LookupBase("scheduler.mode"));
    TEST_CHECK(bronx::BxConfig::LoadFromYaml(YAML::Load("scheduler: {mode: work_stealing}")));
    TEST_CHECK(bronx::BxConfig::LoadFromYaml(YAML::Load("scheduler: {mode: shared}")));

    bronx::BxIoManager iom(2, "config-steal");
    std::atomic<bool> release{false};
    const bool posted = iom.post([&] {
        const int owner = bronx::GetThreadId();
        const bool queued = iom.post([&, owner] {
            TEST_CHECK(owner != bronx::GetThreadId());
            release = true;
        });
        TEST_CHECK(queued);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!release.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
    });
    TEST_CHECK(posted);
    iom.stop();
    TEST_CHECK(release.load());
    TEST_CHECK(iom.getQueueStats().stolen > 0);
}
}

int main() {
    const int status = stack_test::runChild([] {
        test_config();
        return TEST_SUMMARY();
    });
    return stack_test::exited(status) ? 0 : 1;
}
