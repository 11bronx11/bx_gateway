#pragma once

#include <cstddef>
#include <source_location>
#include <string_view>

namespace bronx_test {

void check(bool ok, std::string_view expr,
           std::source_location loc = std::source_location::current());
void run(const char* name, void (*test)());
void test_parse();
void test_write();
void test_body();

} // namespace bronx_test

#define HTTP_CHECK(expr) ::bronx_test::check(bool(expr), #expr)
