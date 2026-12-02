# 开发说明

## 构建

目标为 Linux、C++20，当前汇编后端支持 AArch64 和 x86_64。依赖 CMake 3.20+、C++ 编译器、Boost 1.92.0、yaml-cpp、OpenSSL 3.5.10、jsoncpp 和 pthread。SQLite amalgamation 和 jwt-cpp 头文件已在 `third_party/` 中。

Ubuntu 依赖示例：

```bash
sudo apt install cmake g++ libyaml-cpp-dev libjsoncpp-dev
```

从完整的 Boost 1.92.0 CMake 发布包安装 Beast、LexicalCast 及其依赖。压缩包 SHA-256 为 `9bed76128d4e46755dbe818487788c6fceb6f72b378f4daa49b7e1e600d9088d`。源码包和安装前缀均包含 Boost Software License 1.0。[Boost 1.92.0 发布页](https://github.com/boostorg/boost/releases/tag/boost-1.92.0)

```bash
cmake -S boost-1.92.0 -B boost-1.92.0/build \
  -DBOOST_INCLUDE_LIBRARIES='beast;lexical_cast' -DBUILD_TESTING=OFF \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local/boost-1.92.0"
cmake --build boost-1.92.0/build --parallel 4
cmake --install boost-1.92.0/build
install -D -m 0644 boost-1.92.0/LICENSE_1_0.txt \
  "$HOME/.local/boost-1.92.0/share/boost-1.92.0/LICENSE_1_0.txt"
```

主构建通过 `Boost::headers` 使用该前缀。自定义前缀时为 CMake 和独立 fuzz Makefile 指定同一个 `Boost_ROOT`。配置和编译都验证版本，构建可离线执行。

先将 OpenSSL 3.5.10 按锁定的校验值构建到独立前缀。使用当前 checkout 的新目录配置。[OpenSSL 构建说明](../../tls_test/README.md#openssl-依赖)

```bash
cmake -S . -DOPENSSL_ROOT_DIR="$HOME/.local/openssl-3.5.10" -B build-bx -DCMAKE_BUILD_TYPE=Debug
cmake --build build-bx --parallel 4
```

主产物为 `bin/gw`、`bin/hub`、`bin/banctl`、`lib/libbronx_core.a`，同时导出构建目录中的 `compile_commands.json`。测试默认关闭，启用方法见[测试入口](TESTING.md)。多个普通构建目录共用仓库根的产物路径，按顺序构建。

ASan/UBSan 和 TSan 分别配置，按改动构建相关 target：

```bash
cmake -S . -DOPENSSL_ROOT_DIR="$HOME/.local/openssl-3.5.10" -B build-bx-asan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=address,undefined
cmake -S . -DOPENSSL_ROOT_DIR="$HOME/.local/openssl-3.5.10" -B build-bx-tsan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=thread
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

## 网关 TLS

业务监听和每个上游可独立启用 TLS。在业务 YAML 中引用 profile 后生效。路径以网关运行根为基准。下面用 `front` 做入站，`backend` 做出站。上游 TCP 连接地址、证书校验身份、SNI 和 HTTP Host 各自按对应配置处理。

```yaml
server:
  address: 0.0.0.0:8443
  tls_profile: front

tls:
  handshake_ms: 5000
  shutdown_ms: 500
  inbound_limit: 128
  outbound_limit: 128
  servers:
    front:
      min_version: "1.2"
      max_version: "1.3"
      allow_no_alpn: false
      default:
        chain: certs/default-chain.pem
        key: certs/default-key.pem
      sites:
        - names: [www.example.com, "*.site.example.com"]
          chain: certs/site-chain.pem
          key: certs/site-key.pem
      session_ids: 1024
      tickets: 2
      session_seconds: 3600
      ticket_rotate_seconds: 3600
  clients:
    backend:
      ca: certs/backend-ca.pem
      sessions: 1024
      sessions_per_peer: 2
      session_bytes: 4194304

upstreams:
  - name: app
    endpoints:
      - host: 127.0.0.1
        port: 9443
        tls_profile: backend
        tls_name: backend.example.com
        tls_sni: backend.example.com
```

监听地址、端口及明文和 TLS 模式变更通过重启生效。同模式换证书使用管理端 `POST /reload`。新连接选新证书，已握手连接持有原证书上下文。省略 `tls_name` 时校验 endpoint 的 `host`。DNS 身份缺省用作 SNI。IP 身份默认无 SNI。证书通过 SAN 校验。无 ALPN 的对端可由各 profile 显式允许。TLS 连接与握手指标由管理端 `/metrics` 输出。白盒验收入口见 [TLS 测试](../../tls_test/README.md#回归入口)。

## 改动边界

优先使用现有 `BxIoManager`、Fiber、socket wrapper 和中间件接口。调度、hook、解析器、同步协议和存储改动应带直接理由与对应回归；验证时保留失败现场和诊断信息。运行日志、数据库、证书、依赖目录及已有构建产物不属于文档整理范围。
