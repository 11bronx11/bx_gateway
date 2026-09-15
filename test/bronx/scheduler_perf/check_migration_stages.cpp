#define main migration_original_main
#include "../test_fiber_migration.cpp"
#undef main
#include <cstdio>

int main() {
    const int status = stack_test::runChild([] {
        auto stage = [](const char* name, auto function) {
            const auto begin = std::chrono::steady_clock::now();
            function();
            const double ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - begin).count();
            std::printf("STAGE %s %.3f ms\n", name, ms);
            std::fflush(stdout);
        };
        stage("thread_handoff", test_thread_handoff);
        stage("early_wakeup", test_early_wakeup);
        stage("duplicate_dispatch", test_duplicate_dispatch);
        stage("cancel_after_migration", test_cancel_after_migration);
        return TEST_SUMMARY();
    });
    return stack_test::exited(status) ? 0 : 1;
}
