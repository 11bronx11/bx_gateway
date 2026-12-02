# Bronx

Linux 上的 C++20 有栈协程网络框架，提供 HTTP/1.1 API 网关和独立的 IP 封禁控制面。
产品入口为 `gw`、`hub`、`banctl`，主构建生成 `bronx_core` 静态库。

文档于 2026-11-27 按当前源码与 CMake 重新整理：

| 目录 | 用途 |
| --- | --- |
| [当前开发资料](docs/current/README.md) | 接手地图、构建、回归入口、日志排障和隔离 Demo |
| [历史归档](docs/archive/README.md) | 旧计划、旧交接、历史测试报告、压测对比及结果文件 |

建议先读[接手地图](docs/current/HANDOFF.md)，再看[开发说明](docs/current/DEVELOPMENT.md)和[测试入口](docs/current/TESTING.md)。
旧性能数据和通过数已退出当前开发依据。本轮只核查源码和整理文档，未构建、运行测试或启动服务。

从仓库根目录构建：

```bash
cmake -S . -DOPENSSL_ROOT_DIR="$HOME/.local/openssl-3.5.10" -B build-bx -DCMAKE_BUILD_TYPE=Debug
cmake --build build-bx --parallel 4
```

构建使用固定版本的 OpenSSL。安装命令和校验值见 [TLS 实验环境](tls_test/README.md#openssl-依赖)。配置位置与独立 sanitizer 构建见开发说明。修改前遵守本地 `AGENTS.md` 的工程约束。
