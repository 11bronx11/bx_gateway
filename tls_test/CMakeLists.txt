unset(EXECUTABLE_OUTPUT_PATH)

add_executable(test_tls_fixture
    test_tls_fixture.cpp
    tls_fixture.cpp
    reference_peer.cpp
    scripted_stream.cpp)
target_link_libraries(test_tls_fixture OpenSSL::SSL OpenSSL::Crypto)

foreach(test test_tls test_tls_stream test_tls_system)
    add_executable(${test} ${test}.cpp tls_fixture.cpp reference_peer.cpp)
    target_link_libraries(${test} bronx_core)
endforeach()

target_sources(test_tls_stream PRIVATE scripted_stream.cpp)
target_include_directories(test_tls_stream PRIVATE ${PROJECT_SOURCE_DIR}/src/bronx/tls/src)

add_executable(test_gw_tls test_gw_tls.cpp tls_fixture.cpp)
target_link_libraries(test_gw_tls bronx_core)
