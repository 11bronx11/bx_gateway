# 测试入口

这是一份根据当前 CMake 和测试源码整理的开发索引。2026-11-27 本轮未构建或执行这些测试；测试存在不等于当前已通过。

## 起步

本项目没有注册 CTest 测试。构建 target 后直接运行构建树中的 executable：

```bash
cmake -S . -DOPENSSL_ROOT_DIR="$HOME/.local/openssl-3.5.10" -B build-bx-tests -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-tests --target test_gw_proxy test_ipban_resync --parallel 4
./build-bx-tests/test/gateway/test_gw_proxy
./build-bx-tests/test/ipban/test_ipban_resync
```

## 按改动选择

| 改动 | 优先阅读或运行的 target | CMake 清单 |
| --- | --- | --- |
| 上下文与 Fiber | `test_ctx`、`test_fiber`、`test_fiber_migration`、`test_fiber_errno` | [bronx](../../test/bronx/CMakeLists.txt) |
| 调度与 reactor | `test_scheduler_basic`、`test_scheduler_stealing`、`test_scheduler_config`、`test_timer`、`test_iomanager_cancel` | [bronx](../../test/bronx/CMakeLists.txt) |
| 生命周期、队列和 offload | `test_core_lifecycle`、`test_task_queue`、`test_fiber_sync_races`、`test_fiber_queue`、`test_offload_migration`、`test_iomanager_drain`、`test_cpu_pool` | [bronx](../../test/bronx/CMakeLists.txt) |
| 应用、配置、网络和日志 | `test_app_lifecycle`、`test_app_shutdown`、`test_config_contracts`、`test_net_abstractions`、`test_log_defaults`、`test_log_json` | [bronx](../../test/bronx/CMakeLists.txt) |
| 通用 TLS | `test_tls_fixture`、`test_tls`、`test_tls_stream`、`test_tls_system` | [TLS 实验环境](../../tls_test/README.md) |
| HTTP 解析、body、连接和代理 | `test_gw_parser`、`test_gw_body`、`test_gw_connection`、`test_gw_proxy`、`test_gw_boundary` | [gateway](../../test/gateway/CMakeLists.txt) |
| 网关治理与指标 | `test_gw_builtin`、`test_gw_core`、`test_gw_reload_offload`、`test_gw_metrics`、`test_gw_metrics_upstream` | [gateway](../../test/gateway/CMakeLists.txt) |
| 动态封禁 | `test_ipban_proto`、`test_ipban_guard`、`test_ipban_resync`、`test_ipban_report`、`test_ipban_db`、`test_ipban_persist` | [ipban](../../test/ipban/CMakeLists.txt) |

表中列的是选用入口，具体断言、运行参数与资源影响见对应测试。调度回归覆盖单 worker FIFO 顺序、多 worker 窃取、绑定任务和关停排空。协程和并发改动应运行相关用例及适用的 sanitizer。

## 真实进程回归

[test/api_gw/](../../test/api_gw/) 启动真实 `gw`、`hub`、`banctl`，CMake 已声明对产品二进制的依赖：

```bash
cmake --build build-bx-tests --target test_api_gw_process test_api_gw_chain --parallel 4
./build-bx-tests/test/api_gw/test_api_gw_process
./build-bx-tests/test/api_gw/test_api_gw_chain
```

| target | 用途 |
| --- | --- |
| `test_api_gw_process` | 启动、框架重载、admin 重载、日志与停止 |
| `test_api_gw_chain` | 代理、安全中间件、Hub、Guard、banctl、SQLite 和指标链路 |
| `test_api_gw_lifecycle`、`test_api_gw_journey` | 更广的生命周期与业务闭环 |
| `test_api_gw_trace` | trace 管理和追踪行为 |

隔离规则以 [test_support.h](../../test/api_gw/test_support.h) 为入口：每轮使用独立 `/tmp` 运行根、loopback 端口、UDS、日志和 SQLite；退出时清理自己创建的资源。新增进程测试用 deadline 等待、RAII 回收和子进程诊断，避免改写正式 YAML/数据库。

## 请求解析器 fuzz

[test/fuzz/Makefile](../../test/fuzz/Makefile) 独立编译解析器相关单元，需要支持 libFuzzer 的 `clang++`：

```bash
cd test/fuzz
make
make run-req
# 单个崩溃样本复现：make repro-req CRASH=crashes/crash-xxxx
```

`run-req` 持续运行，按本轮验证预算停止；产物留在 fuzz 本地目录。harness 应复刻 [conn.cpp](../../src/gateway/conn.cpp) 的收齐头块后一次解析契约，见 [fuzz_req_parser.cc](../../test/fuzz/fuzz_req_parser.cc)。历史运行次数不能替代本次执行结果。

## 历史资料

旧压测、容量对比、调度器实验结果和历史通过数均已[归档](../archive/README.md)，退出当前开发验收依据。现有压力/负载工具及回归源码保留原位，本索引不安排执行压测。
