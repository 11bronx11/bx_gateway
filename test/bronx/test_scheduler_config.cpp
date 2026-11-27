#include "config.h"
#include "reactor.h"
#include "stack_test_util.h"
#include "test_util.h"
#include "util.h"

#include <atomic>
#include <chrono>
#include <thread>

namespace {
using Mode = bronx::BxScheduler::Mode;

void loadMode(const char* mode) {
    YAML::Node root;
    root["scheduler"]["mode"] = mode;
    bronx::BxConfig::LoadFromYaml(root);
}

void test_config() {
    auto config = bronx::BxConfig::LookupBase("scheduler.mode");
    TEST_CHECK(bool(config));
    if (!config) return;
    TEST_CHECK(config->toString() == "shared");
    TEST_CHECK(bronx::BxScheduler::DefaultMode() == Mode::SharedFifo);
    bronx::BxIoManager existing(2, "config-existing");
    TEST_CHECK(existing.getMode() == Mode::SharedFifo);

    loadMode("work_stealing");
    TEST_CHECK(config->toString() == "work_stealing");
    TEST_CHECK(existing.getMode() == Mode::SharedFifo);
    {
        bronx::BxScheduler scheduler(2, "config-base");
        TEST_CHECK(scheduler.getMode() == Mode::WorkStealing);
        std::atomic<int> done{0};
        scheduler.post([&] { ++done; });
        scheduler.start();
        scheduler.stop();
        TEST_CHECK_EQ(done.load(), 1);
    }
    {
        bronx::BxIoManager iom(2, "config-steal");
        TEST_CHECK(iom.getMode() == Mode::WorkStealing);
        std::atomic<int> done{0};
        std::atomic<bool> migrated{false};
        std::atomic<bool> release{false};
        iom.post([&] {
            const int owner = bronx::GetThreadId();
            iom.post([&, owner] {
                if (bronx::GetThreadId() != owner) migrated = true;
                release = true;
                ++done;
            });
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (!release.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
        });
        iom.stop();
        TEST_CHECK_EQ(done.load(), 1);
        TEST_CHECK(migrated.load());
        TEST_CHECK(iom.getQueueStats().stolen > 0);
    }
    {
        bronx::BxIoManager explicitFifo(2, "config-override", false, Mode::SharedFifo);
        TEST_CHECK(explicitFifo.getMode() == Mode::SharedFifo);
    }

    // Conversion failures follow BxConfig's existing keep-last-value contract.
    TEST_CHECK(!config->fromString("invalid-mode"));
    loadMode("invalid-mode");
    TEST_CHECK(bronx::BxScheduler::DefaultMode() == Mode::WorkStealing);
    bronx::BxConfig::LoadFromYaml(YAML::Load("scheduler: {mode: [shared]}"));
    TEST_CHECK(bronx::BxScheduler::DefaultMode() == Mode::WorkStealing);

    loadMode("shared");
    TEST_CHECK(bronx::BxScheduler::DefaultMode() == Mode::SharedFifo);
    bronx::BxConfig::LoadFromYaml(YAML::Load("{}"));
    {
        bronx::BxIoManager shared(2, "config-shared");
        TEST_CHECK(shared.getMode() == Mode::SharedFifo);
        std::atomic<int> done{0};
        shared.post([&] { ++done; });
        shared.stop();
        TEST_CHECK_EQ(done.load(), 1);
        TEST_CHECK_EQ(shared.getQueueStats().stolen, uint64_t(0));
    }
    {
        bronx::BxIoManager explicitSteal(2, "config-explicit-steal", false, Mode::WorkStealing);
        TEST_CHECK(explicitSteal.getMode() == Mode::WorkStealing);
    }
    existing.stop();
}
}

int main() {
    const int status = stack_test::runChild([] {
        test_config();
        return TEST_SUMMARY();
    });
    return stack_test::exited(status) ? 0 : 1;
}
