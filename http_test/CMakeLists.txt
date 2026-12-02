cmake_minimum_required(VERSION 3.20)
project(BronxHttpTest LANGUAGES CXX)

if(NOT Boost_ROOT)
    if(DEFINED ENV{Boost_ROOT})
        set(Boost_ROOT "$ENV{Boost_ROOT}")
    else()
        set(Boost_ROOT "$ENV{HOME}/.local/boost-1.92.0")
    endif()
endif()
find_package(Boost 1.92.0 EXACT CONFIG REQUIRED PATHS "${Boost_ROOT}" NO_DEFAULT_PATH)

set(root "${CMAKE_CURRENT_SOURCE_DIR}/..")
add_executable(test_http
    test_http.cpp
    test_parse.cpp
    test_write.cpp
    test_body.cpp
    scripted_socket.cpp
    "${root}/src/gateway/http/http_msg.cpp"
    "${root}/src/gateway/http/http_parse.cpp"
    "${root}/src/gateway/http/http_write.cpp"
    "${root}/src/gateway/http/body.cpp"
    "${root}/src/gateway/http/buf.cpp"
    "${root}/tools/pool.cpp")
target_compile_features(test_http PRIVATE cxx_std_20)
target_include_directories(test_http PRIVATE
    "${root}/src/gateway/include"
    "${root}/src/gateway/http"
    "${root}/src/bronx/core/include"
    "${root}/src/bronx/net/include"
    "${root}/src/bronx/env/include"
    "${root}/src/bronx/tls/include"
    "${root}/tools")
target_link_libraries(test_http PRIVATE Boost::headers)

set(BRONX_SANITIZE "" CACHE STRING "Enable sanitizers, e.g. address,undefined")
if(BRONX_SANITIZE)
    target_compile_options(test_http PRIVATE -fsanitize=${BRONX_SANITIZE} -fno-omit-frame-pointer)
    target_link_options(test_http PRIVATE -fsanitize=${BRONX_SANITIZE})
endif()
