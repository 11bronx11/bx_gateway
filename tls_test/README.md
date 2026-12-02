# Bronx TLS 实验环境

2026-12-02。此目录的白盒验收范围为 TLS 引擎、Stream、证书配置和会话。用独立 OpenSSL 对端交叉验证，真实 I/O 仅使用进程内 loopback。[TLS 子系统详细设计](<../Bronx TLS 子系统详细设计（2026-12-01）.md>)

## OpenSSL 依赖

Bronx 固定使用 OpenSSL 3.5.10。Linux AArch64 的验证前缀为 `/home/bronx/.local/openssl-3.5.10`。在独立的工作目录下载官方发行包，校验 SHA-256，再安装共享库。TLS 和 JWT 通过同一对 CMake imported target 使用这套库。[OpenSSL 3.5.10](https://github.com/openssl/openssl/releases/tag/openssl-3.5.10)

```bash
tls_prefix="$HOME/.local/openssl-3.5.10"
curl -fLO https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz
printf '%s\n' '809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03  openssl-3.5.10.tar.gz' | sha256sum -c -
tar -xzf openssl-3.5.10.tar.gz
cd openssl-3.5.10
./Configure --prefix="$tls_prefix" --openssldir="$tls_prefix/ssl" --libdir=lib \
  shared no-tests no-async no-quic no-dtls no-ktls no-thread-pool no-autoload-config \
  "-Wl,-rpath,$tls_prefix/lib"
make -j4
make install_sw
```

CMake 缺省使用 `$HOME/.local/openssl-3.5.10`，也可通过 `OPENSSL_ROOT_DIR` 指定前缀。CMake 检查选中的头文件和共享库路径都位于同一前缀。发布时核对实际加载的 `libssl.so.3`、`libcrypto.so.3` 和 provider。默认 provider 内建于 libcrypto。`OPENSSL_MODULES` 影响外部模块的查找位置。

```bash
ldd bin/gw | grep -E 'libssl|libcrypto'
"$tls_prefix/bin/openssl" version -a
"$tls_prefix/bin/openssl" list -providers
```

## 运行基础夹具与通用 TLS 回归

```bash
cmake -S . -B build-bx-tls-test -DOPENSSL_ROOT_DIR="$HOME/.local/openssl-3.5.10" \
  -DBRONX_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-bx-tls-test --target test_tls_fixture test_tls test_tls_stream test_tls_system test_gw_tls --parallel 4
./build-bx-tls-test/tls_test/test_tls_fixture
./build-bx-tls-test/tls_test/test_tls
./build-bx-tls-test/tls_test/test_tls_stream
./build-bx-tls-test/tls_test/test_tls_system
./build-bx-tls-test/tls_test/test_gw_tls
```

`test_tls_fixture` 只链接 OpenSSL，使用内存生成的证书。它运行双 OpenSSL 端点的 TLS 1.2/1.3 分片交换、1 MiB 明文、证书负例、传输故障脚本和真实 loopback，验证夹具本身。Bronx 的引擎、Stream 和 Fiber 行为由下面的 L1–L3 入口验证。

## 回归入口

| 目标 | 白盒覆盖 |
| --- | --- |
| `test_tls_fixture` | 双 OpenSSL 参考端、内存传输、脚本 I/O、动态端口 loopback。 |
| `test_tls` | Bronx 分别作为 TLS 1.2/1.3 客户端和服务端。256 B BIO，1 B/37 B 分片，WANT 重试、1 MiB 明文、KeyUpdate、坏记录零明文、握手截断、`close_notify`、ALPN 与 ERR 隔离。 |
| `test_tls_stream` | 向生产驱动的 I/O 接缝注入短读、短写、EINTR、EAGAIN 和等待失败。实际 loopback 验证绝对期限、Fiber 迁移、取消挂起的读写、关闭通知已发送后的等待超时，以及 Fiber、fd 和 reactor 注册回收。 |
| `test_tls_system` | 验证证书时间与用途、DNS/IP SAN、SNI 选证、ALPN、PEM 预载、TLS 1.2 Session ID 和 TLS 1.2/1.3 Ticket 恢复、缓存上限、过期、轮换以及代次隔离。 |
| `test_gw_tls` | 进程内直接驱动网关入口和上游池。检查证书重载、在途和空闲连接 drain、双向握手配额、HTTPS 探活、原生 scheme、100 Continue、连接归还，以及 TLS 1.2/1.3 的四种 WS 传输组合、预读和双向背压。 |

构建产物位于构建树的 `tls_test/`。ASan/UBSan 和 TSan 各使用独立构建目录，执行相同的白盒目标。OpenSSL 共享库使用上述前缀的独立构建。[构建入口](../CMakeLists.txt)

## 复用夹具

| 夹具 | 接口与约束 |
| --- | --- |
| `MemoryTransport` | 测试侧的有界密文字节通道，两条组成双向链路。支持分片、暂停、EOF 和指定位置的单字节变动。按实际取出和投喂量推进游标。 |
| `ScriptedStream` | 测试侧脚本描述每次底层读、写、等待的结果。生产 socket 和测试脚本通过 TLS 驱动的私有 I/O 接缝提供读、写、等待结果。生产和脚本共用同一套 BIO 推进、重试和提交逻辑。脚本断言实际发出的密文、驱动调用顺序及归还状态。 |
| `TlsFixture` | 生成临时 CA、服务端证书和私钥，分别构建客户端、服务端上下文。夹具提供有效、过期、未生效、仅 CN 和限客户端用途的证书。需要文件输入的用例用 `TestPem` 在独立临时目录保存 PEM。 |
| `ReferencePeer` | 直接使用 OpenSSL，支持在 BIO pair 或非阻塞 loopback socket 上握手、读写和关闭。对端可替换为 Bronx 的内存引擎或 Stream。 |
| 推进控制器 | `drive_tls` 执行每一轮，限制总轮数、总耗时和连续无进展轮数。暂停、恢复、推进到指定条件和每轮断言由用例控制。 |

固定种子只用于应用数据、分片和故障落点。缓存 TTL 和真实 reactor 等待使用单调时钟。OpenSSL 的票据有效期和 X.509 验证使用实际时间。loopback 通过绑定端口 0 分配端口，由夹具保留监听 socket。复用仓库现有的线程/Fiber 生命周期观测和进程清理逻辑。[现有 Stream 合同](../src/bronx/net/include/stream.h#L9) · [现有迁移与取消用例](../test/bronx/test_fiber_migration.cpp#L160) · [网关进程测试支持](../test/api_gw/test_support.h)

## 关键断言

- 写失败用例只发起一次上层写。脚本先接受 137 B 密文，等待后再接受 200 B，最后返回 `EPIPE`。断言后续每次 write 都从原密文游标续写，已发送部分密文时仍向上返回失败，连接退出复用。
- 读结束用例先比对完整明文，再检查 `close_notify` 返回 0，裸 FIN 返回截断错误。真实关闭用例通过小 socket 缓冲区让写 Fiber 真正挂起，再关闭连接并检查资源计数。
- 恢复测试使用两条独立 TCP，以 `SSL_session_reused()` 确认结果。TLS 1.3 在读取首段应用数据时处理票据。独立 OpenSSL 对端向不同 SNI 站点或代次提交旧会话，断言回退到完整握手。[OpenSSL 会话回调](https://docs.openssl.org/3.5/man3/SSL_CTX_sess_set_get_cb/)

网关用例在本进程内使用动态 loopback 端口和临时 PEM，由测试直接构建快照、调用 handler、连接池和隧道。
