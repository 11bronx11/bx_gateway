#include "lifecycle_test_util.h"
#include "app.h"
#include <thread>

using namespace lifecycle_test;

namespace {
class StopApp : public bronx::BxApplication {
public:
    bool failStart = false;
    bool throwBegin = false;
    bool throwEnd = false;
    int begins = 0, ends = 0;
    std::thread::id manager = std::this_thread::get_id();
protected:
    bool onStart() override {
        starting = true;
        std::thread requester([&] { stop(); stop(); });
        requester.join();
        require(begins == 0, "stop hook overlapped onStart");
        starting = false;
        if (failStart) throw std::runtime_error("start probe");
        return true;
    }
    void onStopBegin() override {
        require(!starting && manager == std::this_thread::get_id(), "wrong stop context");
        ++begins;
        stop();
        if (throwBegin) throw std::runtime_error("begin probe");
    }
    void onStopEnd() override {
        require(begins == 1, "stop end preceded begin");
        ++ends;
        if (throwEnd) throw std::runtime_error("end probe");
    }
    bool starting = false;
};

void phases() {
    StopApp app;
    TEST_CHECK_EQ(app.run(), 0);
    TEST_CHECK_EQ(app.begins, 1);
    TEST_CHECK_EQ(app.ends, 1);
}
void exceptions() {
    StopApp app;
    app.failStart = app.throwBegin = app.throwEnd = true;
    TEST_CHECK_EQ(app.run(), 1);
    TEST_CHECK_EQ(app.begins, 1);
    TEST_CHECK_EQ(app.ends, 1);
}
void early_stop() {
    StopApp app;
    app.stop();
    TEST_CHECK_EQ(app.begins, 0);
    TEST_CHECK_EQ(app.run(), 0);
    TEST_CHECK_EQ(app.begins, 1);
    TEST_CHECK_EQ(app.ends, 1);
}
}
int main(int argc, char** argv) {
    const Case cases[]{{"stop-phases", phases}, {"stop-exceptions", exceptions}, {"early-stop", early_stop}};
    return run(argc, argv, cases);
}
