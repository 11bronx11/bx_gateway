# 开发说明

## 构建

目标为 Linux、C++20，当前汇编后端支持 AArch64 和 x86_64。依赖 CMake 3.20+、C++ 编译器、yaml-cpp、OpenSSL、jsoncpp 与 pthread；SQLite amalgamation 和 jwt-cpp 头文件已在 `third_party/` 中。

Ubuntu 依赖示例：

```bash
sudo apt install cmake g++ libyaml-cpp-dev libssl-dev libjsoncpp-dev
```

使用当前 checkout 的新目录配置，避免复用旧 `sylar-main` 的缓存：

```bash
cmake -S . -B build-bx -DCMAKE_BUILD_TYPE=Debug
cmake --build build-bx --parallel 4
```

主产物为 `bin/gw`、`bin/hub`、`bin/banctl`、`lib/libbronx_core.a`，同时导出构建目录中的 `compile_commands.json`。测试默认关闭，启用方法见[测试入口](TESTING.md)。多个普通构建目录共用仓库根的产物路径，按顺序构建。

ASan/UBSan 和 TSan 分别配置，按改动构建相关 target：

```bash
cmake -S . -B build-bx-asan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=address,undefined
cmake -S . -B build-bx-tsan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=thread
```

两者输出分别为 `bin-address-undefined/`、`lib-address-undefined/` 和 `bin-thread/`、`lib-thread/`。配置命令和独立目录不构成 sanitizer 已通过的证据。

## 运行根与配置

`gw`、`hub` 根据 `/proc/self/exe` 的上两级目录确定运行根；通常直接使用仓库 `bin/` 的产物。复制二进制时必须配套正确的运行根布局。

| 文件 | 用途 |
| --- | --- |
| [api_gw/bin/bronx.yml](../../api_gw/bin/bronx.yml) | gw 框架配置 |
| [api_gw/bin/hub_bronx.yml](../../api_gw/bin/hub_bronx.yml) | hub 框架配置 |
| [api_gw/bin/gateway.yml](../../api_gw/bin/gateway.yml) | gw 业务配置 |
| [api_gw/bin/hub.yml](../../api_gw/bin/hub.yml) | hub 业务配置、UDS 与 SQLite 路径 |

`SIGHUP` 走应用的框架配置重载；网关 admin 的 `POST /reload` 重建业务快照。排查配置问题时分别看 [app.cpp](../../src/bronx/misc/src/app.cpp)、[gw.cpp](../../api_gw/gw.cpp) 和 [gateway.cpp](../../src/gateway/gateway.cpp)。

业务 YAML 和 `api_gw/bin/db/hub.db` 是已有运行输入，修改前遵守本地 `AGENTS.md` 的明确授权要求。回归使用隔离 harness，手动演示使用 [Demo](DEMO.md)。

## 改动边界

优先使用现有 `BxIoManager`、Fiber、socket wrapper 和中间件接口。调度、hook、解析器、同步协议和存储改动应带直接理由与对应回归；验证时保留失败现场和诊断信息。运行日志、数据库、证书、依赖目录及已有构建产物不属于文档整理范围。
