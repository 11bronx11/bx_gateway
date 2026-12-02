#include "http_test.h"
#include <iostream>
#include <stdexcept>
#include <string>

namespace bronx_test {

static size_t checks = 0;
static size_t cases = 0;
static size_t failed = 0;

void check(bool ok, std::string_view expr, std::source_location loc) {
    ++checks;
    if(ok) return;
    throw std::runtime_error(std::string(loc.file_name()) + ":" + std::to_string(loc.line())
                             + ": " + std::string(expr));
}

void run(const char* name, void (*test)()) {
    ++cases;
    try {
        test();
        std::cout << "PASS " << name << '\n';
    } catch(const std::exception& e) {
        ++failed;
        std::cerr << "FAIL " << name << " " << e.what() << '\n';
    }
}

} // namespace bronx_test

int main() {
    using namespace bronx_test;
    test_parse();
    test_write();
    test_body();
    std::cout << cases << " cases, " << checks << " checks, " << failed << " failed\n";
    return failed != 0;
}
