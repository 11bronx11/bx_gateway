# Bronx TLS 实验环境

2026-12-01。实验环境只建立 TLS 客户端、服务端和传输介质。围绕握手、明文交付、背压、取消、会话恢复和资源回收组织用例。用独立 OpenSSL 对端与 Bronx 交叉验证，在纯内存和真实 Fiber 两层完成大部分正确性检查。[TLS 子系统详细设计](<../Bronx TLS 子系统详细设计（2026-12-01）.md>)

## 运行基础夹具验证

```bash
cmake -S . -B build-bx-tls-test -DBRONX_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-bx-tls-test --target test_tls_fixture --parallel 4
./build-bx-tls-test/tls_test/test_tls_fixture
```

`test_tls_fixture` 只链接 OpenSSL，使用内存生成的证书。它运行双 OpenSSL 端点的 TLS 1.2/1.3 分片交换、1 MiB 明文、证书负例、传输故障脚本和真实 loopback，验证夹具本身。Bronx 的引擎、Stream 和 Fiber 行为由下面的 L1–L3 入口在对应生产接口落地后验证。

## 实验环境的后续入口

| 层级 | 可执行目标 | 责任 |
| --- | --- | --- |
| L1 | `test_tls` | 直接驱动客户端和服务端的 `BxTls`。覆盖小 BIO、密文分片、WANT 重试、应用字节进出、控制记录和关闭。 |
| L2 | `test_tls_stream` | 通过脚本精准注入短读短写、等待和错误，再用 loopback 和真实 `BxIoManager` 验证 I/O 等待、绝对期限、取消和 worker 迁移。 |
| L3 | `test_tls_system` | 验证证书身份和 SNI、会话恢复与缓存边界、配置代次隔离、方向限额和资源归还。 |

目录位于仓库根目录 `tls_test/`，随顶层 `BRONX_BUILD_TESTS` 构建，产物保留在构建树。链接 Bronx 的目标沿用项目测试工具。日常跑 L1/L2，处理恢复和资源时加 L3。网关集成和性能基准独立调度。[构建入口](../CMakeLists.txt#L97) · [现有测试目标组织](../test/bronx/CMakeLists.txt)

## 复用夹具

| 夹具 | 接口与约束 |
| --- | --- |
| `MemoryTransport` | 测试侧的有界密文字节通道，两条组成双向链路。支持分片、暂停、EOF 和指定位置的单字节变动。按实际取出和投喂量推进游标。 |
| `ScriptedStream` | 测试侧脚本描述每次底层读、写、等待的结果。当前生产设计用 `BxSocket` 的 `MSG_DONTWAIT` 加 `BxIoManager`，所以单独实现公开 `Stream` 无法覆盖真实驱动。实施时把读、写、等待收敛到 TLS 驱动的私有接缝。生产和脚本共用同一套 BIO 推进、重试和提交逻辑。脚本断言实际发出的密文、驱动调用顺序及归还状态。 |
| `TlsFixture` | 生成临时 CA、服务端证书和私钥，分别构建客户端、服务端上下文。基础夹具提供有效和过期证书，错误名称由客户端校验参数触发。多域名与通配符证书、生产资源快照随对应场景加入。 |
| `ReferencePeer` | 直接使用 OpenSSL，支持在 BIO pair 或非阻塞 loopback socket 上握手、读写和关闭。对端可替换为 Bronx 的内存引擎或 Stream。 |
| 推进控制器 | `drive_tls` 执行每一轮，限制总轮数、总耗时和连续无进展轮数。暂停、恢复、推进到指定条件和每轮断言由用例控制。 |

固定种子只用于应用数据、分片和故障落点。缓存 TTL 使用测试时钟，OpenSSL 的票据有效期、X.509 验证和真实 reactor 等待各走实际时间合同。loopback 通过绑定端口 0 分配端口，由夹具保留监听 socket。复用仓库现有的线程/Fiber 生命周期观测和进程清理逻辑。[现有 Stream 合同](../src/bronx/net/include/stream.h#L9) · [现有迁移与取消用例](../test/bronx/test_fiber_migration.cpp#L160) · [网关进程测试支持](../test/api_gw/test_support.h)

## 首批场景和观测量

- **L1 先打通推进合同。** TLS 1.2/1.3 各完成一次握手、双向应用数据和正常关闭。用小 BIO 加分片覆盖 `WANT_READ` 与待发密文同时存在、`WANT_WRITE` 重试同一个逻辑写、大于单记录的明文、带 `close_notify` 的结束及裸 FIN。以推进轨迹确认关键状态确实出现。[OpenSSL BIO pair](https://docs.openssl.org/3.5/man3/BIO_s_bio/)
- **L2 测实际写了一半时失败。** 脚本让密文依次写出 100 B、等待、再写 200 B、传输失败。检查密文顺序、实际发送游标、向上交付的明文计数、不可复用状态。真实 loopback 覆盖同一 Fiber 等待前后在不同 worker 上执行、重复唤醒仍遵守握手绝对期限、取消与关闭竞争，以及 JWT 交错时的 ERR 和 Fiber errno 隔离。应用数据发送用小规模连接确认普通 TLS 路径的 Fiber 数量。
- **L3 单独证明恢复。** TCP A 完整握手，处理到收到可恢复会话，关闭 A 后建立 TCP B，断言新的连接和 `SSL_session_reused()`。TLS 1.3 在握手完成后等待实际的 ticket 回调。测期限、容量、淘汰、票据失效、配置切换和身份隔离。跨 SNI 或跨代次的服务端负例由独立 OpenSSL 对端实际提交旧会话，另外检查 Bronx 客户端缓存是否提前正确分流。默认交叉对端直接使用锁定版本的 OpenSSL 库，命令行互操作可补充人工诊断。[OpenSSL 会话回调](https://docs.openssl.org/3.5/man3/SSL_CTX_sess_set_get_cb/)

按场景复用数据比对、缓冲高水位、状态推进和资源回收检查。白盒观测记录同一 SSL 同时处于协议步骤中的执行者数量，峰值必须为 1。关停并等待任务退出后，比较活 Fiber、TLS 对象、fd、等待注册和租约与本场景的起始基线。握手并发用例要证明拒绝发生在分配 SSL/BIO 之前，并在一条失败握手释放配额后让下一条进入。速率和全局内存配额在对应治理功能落地后单独验证。组合采用边界值和高风险配对，随机补充分片和故障落点，失败输出种子、版本、容量和步骤轨迹。

产品实现开始后，先在 L1 将一侧端点替换为 `BxTls`，再在 L2 接入 `BxTlsStream` 和真实 `BxIoManager`。L3 接入 TLS 配置、会话和握手限额实现。HTTP、路由、代理、WSS 和产品热重载随网关接入验证。
