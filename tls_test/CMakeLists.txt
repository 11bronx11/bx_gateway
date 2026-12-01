unset(EXECUTABLE_OUTPUT_PATH)

add_executable(test_tls_fixture
    test_tls_fixture.cpp
    tls_fixture.cpp
    reference_peer.cpp
    scripted_stream.cpp)
target_link_libraries(test_tls_fixture OpenSSL::SSL OpenSSL::Crypto)
