set(bronx_test_targets
    test_log_async
    bench_async_log
    stress_async_log
    extreme_async_log
    fatal_barrier_async_log
    test_log_layer
    test_chain_integration
    test_address
    test_socket
    test_socket_smoke
    test_bytearray_strict
    test_bytearray_smoke
    test_util
    test_ctx
    test_fiber
    test_fiber_sanitizer
    test_core_lifecycle
    test_core_integration
    test_kernel_contracts
    test_fiber_migration
    test_fiber_errno
    test_hook_fortify
    test_scheduler_basic
    test_scheduler_stealing
    test_scheduler_config
    test_timer
    test_iomanager_cancel
    test_tcp_server_lifecycle
    test_socket_stream_semantics
    test_chain_e2e
    test_stack_pool
    test_sync
    test_fiber_sync
    test_task_queue
    test_fiber_sync_races
    test_fiber_queue
    test_offload_migration
    test_iomanager_drain
    test_thread_caps
    test_singleton
    test_log_sampling
    test_log_json
    test_log_defaults
    test_app_env_config
    test_app_lifecycle
    test_app_shutdown
    test_framework_app
    test_config_contracts
    test_net_abstractions
    test_offload_fd_leak
    test_cpu_pool
    test_crash_handler)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(BRONX_TEST_CTX_REGS ${CMAKE_CURRENT_SOURCE_DIR}/test_ctx_regs_a64.S)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    set(BRONX_TEST_CTX_REGS ${CMAKE_CURRENT_SOURCE_DIR}/test_ctx_regs_x64.S)
endif()

foreach(target IN LISTS bronx_test_targets)
    add_executable(${target} ${target}.cpp)
    if(target STREQUAL "test_ctx")
        target_sources(${target} PRIVATE ${BRONX_TEST_CTX_REGS})
    endif()
    target_link_libraries(${target} bronx_core)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../other)
endforeach()
