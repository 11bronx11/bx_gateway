# TLS 协议层接入计划：OpenSSL 内存 BIO

自 2026-12-01 起，本文件作为历史基线。当前方案以新版两份文档为准。旧文保留了原探针记录和早期方案，供追溯设计变化。

- [Bronx TLS 子系统升级计划（2026-12-01）](<Bronx TLS 子系统升级计划（2026-12-01）.md>)
- [Bronx TLS 子系统详细设计（2026-12-01）](<Bronx TLS 子系统详细设计（2026-12-01）.md>)

日期：2026-11-27。
状态：历史计划，尚未实施。本文基于编写时的源码、CMake 和 OpenSSL 核查。
编写时源码基线：`d7b470e`；已有未提交的 [Beast 迁移计划](BEAST_MIGRATION_PLAN.md)，本文不改写该文件。

## 1. 目标与已经确定的方向

采用 OpenSSL 的普通 TLS 状态机，通过内存 BIO 交换字节。OpenSSL 负责握手、证书链验证、记录协议、加解密和 TLS 控制消息；Bronx 负责 socket、网络读写、Fiber 等待、deadline、取消、连接池和业务生命周期。

选择它的理由是 BIO 已有正式的内存传输接口，TLS/证书能力成熟，且项目已经通过 JWT 依赖 libcrypto；可以统一现有密码库依赖，在包装层接回 Bronx 的网络体系，无需引入另一套运行时。其默认接口并非自动符合本项目契约，下面的接缝仍需逐项适配。

“内存协议层”在这里表示不把 fd、socket BIO 或会执行网络操作的回调交给 OpenSSL，并不承诺 OpenSSL 永远没有随机数、时间、锁和初始化相关的系统调用。这些正常同步成本可以接受；默认 new/malloc 也可以使用，不以分配器或协程内核改造作为接入前提。

本轮决定：

- 使用维护中的 OpenSSL 3.5 LTS 系列；实施第一阶段锁定具体修补版、来源和构建参数。当前机器的 3.0.13 只用于前期探针，不作为最终依赖已验证的依据。
- 第一版使用普通 TLS 1.2/1.3、默认软件 provider 和有限容量 BIO pair。TLS 引擎只接收/产出内存字节，不接收 Stream，不主动 yield。
- 在现有 `Stream`、`BxSocketStream` 旁增加 `BxTls` 和 `BxTlsStream`，不引入 Asio 的 socket、executor 或另一套 reactor。
- HTTP 继续按 Beast 计划使用纯内存 parser/serializer；它处理明文 HTTP，完全不认识 TLS 密文。
- 支持网关业务口原生 HTTPS、HTTPS 上游以及相应 WSS 字节隧道；admin、Hub HTTP 和 ipban UDS 不因本任务自动启用 TLS。
- 保持现有代码命名、函数和目录组织，具体要求见第 12 节，作为验收项。

当前核查没有发现普通同步 OpenSSL 加内存 BIO 必须修改 OpenSSL 源码、固定全部 Fiber 到 OS 线程或修改 Bronx 上下文切换实现的结构性障碍。需要做的是本项目的接入包装，以及现有直接使用 BxSocket 的调用链适配。

本轮只编写计划，不修改实现、业务 YAML、数据库或 Demo 状态。不实现 QUIC、DTLS、kTLS、sendfile 加密捷径、0-RTT、在线取证书/OCSP/AIA、硬件异步密码引擎、自动证书申请或容量认证。gzip、HTTP chunked 仍按 Beast 计划分工，不归 TLS 处理。

## 2. 最终调用关系与文件组织

```text
接收：BxSocket recv → 密文块 → BxTls 内存状态机 → 明文块
                                              ↓
                         InBuf → Beast parser → ReqCtx / BodyReader

发送：业务 body → Beast serializer → HTTP 明文字节 → BxTls
                                                    ↓ 密文块
                                             Bronx BxSocket send
```

`BxTlsStream` 把外部读写和引擎推进组织起来，对业务提供明文 Stream。这里的 Stream 是本项目的适配层，不交给 OpenSSL 调用。握手成功后继续使用同一个 SSL/BIO 状态处理应用数据、票据、KeyUpdate 和关闭，不能握手后只留下密钥与 fd。

| 文件/类型 | 责任与边界 |
| --- | --- |
| 新增 `src/bronx/net/include/tls.h`、`src/bronx/net/src/tls.cpp` | `BxTls` 纯内存引擎；同文件内组织必要的 `BxTlsConfig`、结果与错误类型；OpenSSL 具体类型优先留在实现文件 |
| 新增 `src/bronx/net/include/tls_stream.h`、`src/bronx/net/src/tls_stream.cpp` | `BxTlsStream : Stream`，持有 socket、引擎、有限缓冲区和驱动状态，协调握手、读写、deadline、取消和关闭 |
| [stream.h](src/bronx/net/include/stream.h)、[sock_stream.h](src/bronx/net/include/sock_stream.h) | 沿用现有抽象和明文实现；TLS 专有握手、诊断、有限关闭接口放在 TLS 类型，不给所有 Stream 强加握手功能 |
| 网关现有 conn/body/io/upstream/ws/pool 文件 | 面向明文 Stream 收发；原始 socket 仅用于地址、统计、取消和确有需要的底层控制，不再旁路读写 TLS 连接 |

第一版只支持完整连接所有权；连接共享状态保活到所有辅助 Fiber 退出，不承诺借用一个外部随时可能销毁的 SSL 或 socket。`SSL_set_bio` 的所有权交接和 BIO pair 另一端分别用 RAII 管理，构造失败、部分构造和正常退出都只能释放一次。

`BxTls` 和 `BxTlsConfig` 的协议/配置构造接口接收已经读入的证书、私钥与 CA 内存，不接文件路径。文件读取留在应用配置准备/offload 层；全局库/provider 初始化另按第 3、7 节组织，不藏进某条连接的首次 read。

## 3. 真正与协程有关的接缝

以下几项才是协程环境需要专门处理的线程状态或执行环境问题。是否 M:N 不是唯一条件：同一线程的两个 Fiber 交错也会污染线程局部状态；切换 OS 线程还可能使恢复后的 Fiber 看见另一份状态。

| 编号 | 机制 | 当前 Bronx 下的决定 |
| --- | --- | --- |
| C01 | `SSL_get_error` 依赖调用所在 OS 线程的 OpenSSL ERR 队列；JWT 也使用 libcrypto | 一次 TLS 操作、返回分类和错误复制在同一个不 yield 的短步骤完成；不把错误队列留到恢复后读取 |
| C02 | raw errno 属于 OS 线程；`GetFiberErrno/SetFiberErrno` 管的是 Bronx Fiber 的独立错误字段 | OpenSSL 操作后立即采样 raw errno，只在适用分类下解释；网络错误在网络调用所在 Fiber 立即采集，跨 Fiber 以值传递，不能让调用者去读辅助 Fiber 的 errno |
| C03 | `OSSL_LIB_CTX_set0_default` 修改线程默认环境；部分 RAND get0 返回线程局部借用对象 | 初版使用稳定的进程默认 context/provider，不按连接切换 thread default，不在连接里缓存线程 DRBG 指针；正常 RAND 调用不要求固定 worker |
| C04 | `SSL_MODE_ASYNC` 使用 OpenSSL 自己的异步 job/栈，暂停 job 要在原 OS 线程恢复 | 不启用该模式，不调用 ASYNC job 接口，不引入异步 engine；这是可选模式与 Fiber 迁移的冲突，不是普通同步 TLS 的限制 |
| C05 | 证书、SNI、ALPN、session、keylog、message、BIO/provider 回调在 OpenSSL 调用栈内部执行 | 回调只做准备好的内存计算，不调用 Bronx I/O、等待式日志、offload 等待或 yield；C++ 异常在回调内部转换成明确失败，不能穿过 C ABI |
| C06 | `OPENSSL_thread_stop` 按 OS 线程清理；`OPENSSL_cleanup` 是全局清理 | Fiber/连接结束不调用它们。连接释放自身资源；库和 provider 生命周期统一组织，并兼顾 JWT 等其他用户 |

这些接缝在本项目包装层解决，不修改 OpenSSL，也不把所有第三方线程状态塞进 Fiber 保存区。普通 OS 抢占不等于 Fiber yield；同步分配或短暂锁等待本身不会让另一个 Bronx Fiber在同一 OS 线程插进当前调用。

### 3.1 不 yield 的计算步骤

在 `tls.cpp` 中集中封装，参照 [fiber.cpp](src/bronx/core/src/fiber.cpp) 对可迁移调用帧和 errno 的处理方式，使用明确的不可内联函数边界；优化构建也检查这个边界。不可内联不是线程隔离机制，关键仍是函数内部及其回调不让出。

每次握手、读、写或关闭步骤依次执行：

1. 确认上一步诊断已复制；清理本线程入口 ERR 队列，初始化本次返回值与 raw errno。
2. 调用一次 `SSL_do_handshake`、`SSL_read_ex`、`SSL_write_ex` 或 `SSL_shutdown`。
3. 立即保存 raw errno；需要分类时，在任何其他 OpenSSL 调用之前执行 `SSL_get_error`。`SSL_shutdown` 返回 0 按其独立合同处理，不能套用 read/write 的返回规则。
4. 复制错误码、必要文本和验证结果到自有结果对象，不把 ERR、get0 接口的借用指针返回给外部；清空已采集队列。诊断字符串有长度/条数上限。
5. 再检查/取出内存 BIO 中的输出；BIO 自身错误独立采集，不能先调用 BIO 把原 TLS 错误队列改掉。
6. 返回状态、字节数和待处理标志；退出函数后才可以等待、记录可能等待的日志或切换 Fiber。

BIO 输入投喂、配置构造及其他可能产生 ERR 的 OpenSSL 操作也使用明确的采集边界，不只包装四个主调用。入口清队列是步骤契约，不是用来掩盖尚未保存的上次错误；JWT 等调用点也应先保存自己的错误再让出，不能依赖线程队列跨 yield 存活。

如果未来确需外部证书查询，使用 OpenSSL 正式的 retry-verify/证书选择返回机制，先退出 OpenSSL，再由 Bronx 完成外部工作并重试。这与启用 `SSL_MODE_ASYNC` 是两回事，本阶段不实现。

### 3.2 可接受的同步成本

new/malloc、内部 pthread 锁及可能的 futex、随机数获取/重播种、时间读取和 fork/PID 检查归为正常运行成本。它们可能占用当前 worker，但不因此认定 OpenSSL 与 Bronx 不兼容。保留安全随机数，不能通过关闭重播种或使用弱随机源换取“零系统调用”。

配置文件、证书/私钥、CA 文件与 provider 的读取/加载放在启动或受控重载准备阶段；握手只使用已经建立的内存对象。不使用会在验证时懒读文件的 CApath，也不把 `SSL_CTX_set_default_verify_paths` 当作已完成信任根预载。自定义 provider 可能引入设备、线程和 I/O，初版不使用。

AArch64 特定版本的 CPU 能力探测可能临时安装/恢复 SIGILL handler；当前 3.0.13 上已观察到，不能直接类推最终 3.5 构建。最终版本在 worker 启动前初始化并核查与现有信号处理的关系。不主动启用 OpenSSL 可选线程池；初始化 async 子库不等于启用了 TLS ASYNC 模式。

## 4. 纯内存引擎契约

### 4.1 状态、输入与输出

引擎区分握手中、已建立、正在关闭、正常关闭和失败；返回值同时表达本次进展、需要输入、存在输出、明文字节数与错误。不把 WANT 简化成唯一的“等可读/等可写”枚举，因为一次步骤可能既需要新输入，又已有密文必须发送。

| 操作/结果 | 契约 |
| --- | --- |
| 创建 | 引用不可变配置，指定 client/server；客户端先设置预期身份、SNI、ALPN，再开始握手 |
| 投喂密文 | 返回实际接收量；BIO pair 有限，允许部分接受，剩余密文由外部保留，不能丢弃或重复投喂 |
| 取出密文 | 取到自有有限缓冲区后返回；不把 BIO 内部指针带到 yield 之后，外部短写保存游标 |
| 读取明文 | 返回本次真实产出；TLS record、recv 块、HTTP chunk、BodyReader 块没有一一对应关系 |
| 写入明文 | 保存未完成逻辑写的参数与内容；成功量按明文字节计，密文发送游标另算 |
| WANT_READ/WANT_WRITE | 表示内存 BIO 的输入/输出需求，不表示调用内部等待了网络；先处理已存在的输出和可推进工作 |
| 对端 close_notify | 正常 TLS 读结束；先交付已经产出的明文，再报告正常 EOF |
| 底层 FIN/错误 | 外部显式通知；BIO 输入结束只通知一次，不能把无数据暂时可读当 EOF |
| 不带 close_notify 的断开 | 按截断或传输失败处理，不启用 `SSL_OP_IGNORE_UNEXPECTED_EOF` 掩盖；该连接不复用 |
| 致命错误 | 保存诊断，进入失败状态，不继续普通读写或尝试正常 `SSL_shutdown` 修复 |

`SSL_pending()==0` 不能证明 BIO、SSL 内部或外部队列均无数据。成功返回也要检查待发输出；TLS 1.3 的票据和 KeyUpdate 可能没有应用明文，却需要继续推进或发送控制记录。

### 4.2 缓冲与重试

第一版使用有限容量 BIO pair，不用默认可无限增长的 memory BIO 承接任意积压。BIO 容量、密文收发队列、明文读取队列和待写明文分别计入连接字节预算；OpenSSL 自身的证书/记录对象开销另行记录，不宣称一个队列上限就限制了全部库内存。

`SSL_write_ex` 返回 WANT 后，原始内容、长度和默认要求的地址继续有效，直到同一个逻辑调用成功或连接失败。第一版把单次有界明文块复制到驱动拥有的稳定缓冲区，不开启 moving-write-buffer 和 partial-write 模式；较大的 Stream 写可以只处理一个块并返回该块的成功量，由调用方继续循环。

不能在 WANT 后换成下一个写任务，不能把 WANT 当作成功，也不能因为 app Fiber 取消就释放 SSL 正在引用的明文。读/写可能需要反方向的 TLS 进展，驱动按固定版本合同协调；尤其写入等待 BIO 输出空间时，先排空密文并重试原写，不能任意插入另一个 SSL 操作。

每轮推进有工作量上限；无进展时等待通知，不 busy-loop。仍有内存可推进工作时，通过现有 Fiber 调度接口在计算步骤之间公平让出，不能在 OpenSSL 栈内让出。

## 5. Stream 驱动与同连接双向读写

### 5.1 初版采用一个引擎拥有者和独立网络泵

仅在 `BxTlsStream` 内部采用以下组织，复用 `BxIoManager`、`BxFiberQueue`、`FiberCondition` 和已有作用域/任务生命周期，不创建 OS 线程或第二套调度器：

| Fiber | 责任 | 不得做的事 |
| --- | --- | --- |
| 引擎驱动 | 唯一访问 SSL/BIO 的执行者，处理 app 请求、密文输入、发送完成、deadline 和取消；等待统一通知 | 不阻塞在原始 socket recv/send，不等待一个尚未完成的 app read 才处理 app write |
| 接收泵 | 按预算向 BxSocket recv，保存密文与网络错误并通知引擎 | 不操作 SSL/BIO，不向业务直接交密文 |
| 发送泵 | 按序发送引擎产出的密文，维护短写游标与发送完成水位，通知引擎 | 不操作 SSL/BIO，不允许其他路径竞争 send |

每条活跃 TLS 连接初版最多三个辅助 Fiber，业务 Fiber 在外部通过 Stream 等待结果。空闲连接也有驱动/队列/栈成本，不声称因此获得某个连接容量；P2 先验证正确性和资源回收，之后才按测量决定是否减少辅助 Fiber。

该组织解决的具体窗口是：WS 接收方向正在等对端数据时，发送方向仍能唤醒引擎、生成密文并发送。不能用“一把 mutex 包住整个 SSL_read 加网络等待”；也不能让单消费者 TaskQueue 执行一个一直等待网络的 read 任务，导致后续 write 永远排在它后面。

### 5.2 队列、通知与背压

- app 最多一个在途读和一个在途写；多个写者在入口串行排队，禁止同时推进一个 SSL。所有权不固定 OS 线程，计算步骤之间允许 Fiber 迁移。
- app read 等待输入时保持为待满足请求，使用驱动自有稳定明文缓冲区；普通 WANT_READ 不占住整个引擎，仍处理可合法推进的反向写。若某个操作 WANT_WRITE，先排输出并优先完成原操作的重试，不能切换成另一个 SSL 写操作；P2 分别验证 read/write 的这些分支。
- 原始 socket 每个方向只有一个网络泵，遵守 [reactor.h](src/bronx/core/include/reactor.h) 的 waiter 约束，不为 TLS 再加第二个 recv 等待者。
- `BxFiberQueue` 的 capacity 是元素个数，必须另有字节预算。大消息切成有界块；接收队列满就暂停新 recv，发送队列满就停止生成更多应用密文。
- 引擎只用非阻塞入队/出队和短临界区；队列满时记录待推进状态，退出计算步骤后等待统一条件。通知锁不得覆盖 OpenSSL 计算、socket 等待或阻塞式 queue push。
- 关闭、错误、deadline、发送完成使用不会被数据队列塞满而丢失的控制状态与唤醒机制；通过条件谓词和状态序号检查避免丢失唤醒。不能为发一个完成通知反过来等引擎清理满队列。
- 明文无人消费时停止继续解密/读入无限应用数据；控制输出留有限预算。控制记录可能排在应用记录后，不能承诺跳过未读正文无限前进；预算耗尽又无法推进时按操作 deadline 失败关闭。
- 网络 recv 可以在上限内预读一个块，不能随着 body 尚未读取就无限拉取整个 HTTP 消息。业务、HTTP 和 TLS 各层的背压保持连通。

P2 必须制造“双向同时写、双方读端暂不消费、收发队列满、WANT_READ 同时带输出、取消与通知竞争”等场景，再进入网关接入。该设计是初版实施方案，尚不是已有实现或已验证的容量结论。

### 5.3 Stream 的返回值和错误

沿用 [Stream](src/bronx/net/include/stream.h) 约定：正数是实际明文字节数，0 是正常读结束，负数是错误；零长度请求按现有单次接口约定处理。`BxByteArray` 仅按最终返回的成功量移动 position；长度转换检查 INT_MAX，不能拿密文字节数移动明文位置。

第一版 `write` 在本次明文块被 SSL 接受且对应密文发送水位已经通过 BxSocket send 后才返回成功；不把“刚入用户队列”说成已经发送。这里同普通 send 一样只保证本地内核接受，不保证对端业务收到。发送失败即使已经发出部分密文，也不能重新加密重发原块冒充继续；失败连接退出复用。

握手入口返回成功前，同样完成本地协商/身份/ALPN 检查并发送截至该步骤已生成的握手密文；不能只看到 SSL 的建立状态就丢下待发 Finished。后续票据等控制输出仍由同一驱动负责。

若读取已得到部分明文而后续遇错，先返回这批有效明文，再在下一次读报告保存的错误。跨 Fiber 结果包括网络错误值、TLS 分类、验证错误和有界诊断，调用方恢复后再设置自己的 Fiber errno；辅助 Fiber 的 errno 不能作为结果通道。

`ETIMEDOUT`、`ECANCELED`、底层连接错误保留来源；TLS 格式/截断错误映射为 `EPROTO`，证书/身份校验失败映射为 `EACCES`，资源不足使用相应错误。详细 TLS 结果单独保存，不能只靠一个 errno 解释所有失败。纯引擎不直接修改业务 Fiber 的错误字段。

`readExact/writeExact` 沿用现有语义，中途失败不返回精确部分进度；需要精确游标的地方继续使用单次 read/write 循环。失败不得在同一连接假装整段未发送而自动重试。

## 6. 当前调用链的冲突与适配决定

下表多是现有 BxSocket 接口与 TLS 连接职责不匹配，属于正常接入工作，不能据此宣称 OpenSSL 与协程不兼容。

| 编号 | 当前源码事实 | 适配与必须验证的结果 |
| --- | --- | --- |
| A01 | [gateway.cpp](src/gateway/gateway.cpp) 的 onConnection 直接构造 GatewayConnection | 在业务 TLS listener 接收后选择固定的 TLS 配置并完成有期限握手，再进入原有 HTTP 流程；握手失败只记连接错误，不发送明文 HTTP 错误 |
| A02 | [conn.cpp](src/gateway/conn.cpp) 持有 m_sock；[body.h](src/gateway/include/body.h)/[body.cpp](src/gateway/body.cpp) 的 InBuf/BodyReader 直接补读 socket | 增加明文 Stream 路径，保留已有 InBuf、池化与观察器；HTTP parser 只能收到解密后的字节。保留 raw socket 也不得旁路读写 |
| A03 | [io.h](src/gateway/include/io.h) 的 SendAll 直接 send | 加 Stream 发送适配，继续处理短写/截止；兼容必要的 socket 调用者，生产 TLS 链路从头到尾走同一 Stream |
| A04 | [upstream.cpp](src/gateway/upstream.cpp) 直接用 usock 收发、计时和重试 | 建连后按 endpoint 配置先握手和验证，再写 HTTP；connect、handshake、write、read 失败分别记账，原有请求重放条件不扩大 |
| A05 | [ws.cpp](src/gateway/include/middlewares/ws.cpp) 双 Fiber 泵直接操作 socket，半关闭直接 shutdown(SHUT_WR) | 两个应用泵改用 Stream，共用一个 TLS 驱动；保留双向预读明文，按第 8 节做 TLS 感知关闭，不能各自 SSL_read/SSL_write 无协调运行 |
| A06 | [conn_pool.cpp](src/gateway/conn_pool.cpp) 池项只有 BxSocket，MSG_PEEK 只看内核缓冲区 | 保存完整 Stream/TLS 状态；使用驱动提供的可复用状态。MSG_PEEK 不能判定 TLS 明文是否清空，也不能把 TLS 控制密文当脏 HTTP 响应 |
| A07 | [ups_group.h](src/gateway/include/ups_group.h) 的 AcqConn 携带 sock 和依赖 UpstreamGroup 存活的裸 endpoint | 增加完整连接状态引用，明确请求持有配置/group 的生命周期；不要丢失 activeConns、mark-once、熔断与归还的既有保证 |
| A08 | [ups_group.cpp](src/gateway/ups_group.cpp) 的 check_ep_http 自行建立 socket，明文发 GET 并读取首行 | TLS endpoint 健康检查复用相同建连、SNI、信任和身份校验配置；Beast 完成后复用其 HTTP 封装，不保留第二套裸 TLS/宽松 HTTP 健康路径 |
| A09 | [tcp_listener.cpp](src/bronx/net/src/tcp_listener.cpp) 的 BxTcpServer 跟踪原始连接，停止时能关闭 socket | 保留底层取消能力，另登记 TLS 驱动的结束等待；raw close 只唤醒/终止传输，不能由关闭方并发 SSL_free |
| A10 | [gateway.cpp](src/gateway/gateway.cpp) 已在 offload 中准备 reload 快照后发布 | TLS 证书/信任配置随新快照离线构建验证；发布后不原地修改活动 SSL_CTX，失败保留旧快照 |
| A11 | [gw.cpp](api_gw/gw.cpp) 启动时读取监听参数并 bind | 初版监听地址、端口、明文/TLS 模式变更要求重启；证书/信任资料允许快照重载，不宣称现有 reload 已支持动态重建 listener |
| A12 | upstream.cpp 的 X-Forwarded-Proto 依赖现有可信代理输入与默认 http | 原生入站 TLS 作为可信 https 来源；明文 listener 仍按 trusted-proxy 规则判断转发信息，不能让任意外部头伪造原生 TLS |
| A13 | [conf.cpp](src/gateway/conf.cpp) 目前解析 host/port/weight 等配置 | 增加可选 profile 引用与身份信息；默认仍为明文，配置解析阶段拒绝缺 profile、空身份、无证书等错误，不临时猜测协议 |
| A14 | [task_queue.h](src/bronx/core/include/task_queue.h) 的 requestClose 关闭任务队列，join 没有网络取消能力/截止参数 | TLS 关闭先发取消、关 socket/唤醒网络泵和条件等待，再组织辅助任务退出及 join；不能先 join 再想办法取消 |

Beast 计划尚未实施，以上 Stream 适配也尚不存在。实施顺序先完成 HTTP 纯内存边界，再替换 I/O 入口；纯 TLS 引擎与驱动可以独立验证，但不在本轮计划里提前改动 HTTP 或内核。

## 7. TLS 配置、验证和热重载

### 7.1 配置与协议政策

建议在现有网关配置结构内增加 TLS profiles，listener/endpoint 引用 profile。以下是待实现的语义，不是当前已存在的 YAML 字段，也不修改 checked-in 配置：

| 配置对象 | 必需语义 |
| --- | --- |
| 服务端 profile | 证书链、私钥、默认站点与预载 SNI 站点表、握手/关闭期限、缓冲预算；加载时核对密钥匹配与链可解析 |
| 客户端 profile | 显式 CA 集合、验证政策、握手/关闭期限、缓冲预算；不提供静默跳过验证的生产选项 |
| 业务 listener | 可选 TLS profile；不配置保持明文。第一版同一 listener 不探测并混用明文与 TLS |
| 上游 endpoint | 可选 TLS profile、预期证书身份和必要的 SNI；端口 443 本身不作为自动启用 TLS 的依据 |
| 预算/期限 | 有限 BIO/队列字节上限、握手并发上限与有限等待；非法、零或溢出值在构建快照时拒绝或按明确默认处理 |

普通 TLS 版本范围限定 1.2–1.3；不启用旧协议、TLS 压缩、重协商、early data 和 post-handshake client authentication。初版不实现客户端证书认证及应用级 session 缓存/跨连接恢复优化；TLS 1.3 对端票据等控制记录仍必须能够正常处理，不因暂未做恢复优化就将其报为脏数据。

ALPN 只声明/选择 `http/1.1`，不能协商尚无实现的 h2。对端不发送 ALPN 时允许按本 listener/endpoint 明确的 HTTP/1.1 约定工作；明确只支持 h2、或返回非预期协议时握手/协议建立失败，不在已有字节流中猜协议。

### 7.2 上游身份校验

必须同时校验证书链、有效期和预期 DNS/IP 身份；不能只检查 `SSL_get_verify_result` 而遗漏名称验证，也不能用一个总返回 true 的 verify callback 绕过失败。

- DNS endpoint 默认以配置的逻辑 host 为验证身份，并发送对应 SNI；DNS 解析得到的连接 IP 不取代证书身份。
- IP 身份使用 IP SAN 校验接口；不把 IP 字符串当 DNS 名称发送 SNI。
- 显式 SNI 与验证身份若需不同，分别配置并明确保留验证；SNI 成功选证书不代表证书可信。HTTP Host 继续由原路由/代理政策决定，也不是自动的证书验证结果。
- CA、链、私钥从受控路径读入并构造成内存对象；不使用懒加载 CA 目录。在线 OCSP/AIA 不在初版范围内，不能声称只做链/名称验证就具备在线吊销检查。
- TLS 验证失败不得回退明文，也不得为了让健康检查通过就放松上游校验。

SNI 服务端回调只查不可变内存表；无 SNI 使用明确配置的默认站点，未知 SNI 初版拒绝。回调中的对象与所有可能被选中的 SSL_CTX 随连接配置一起保活，不能只保留一个裸指针。

### 7.3 快照发布与资源生命周期

初始化在启动受控阶段完成；证书、信任根和新 SSL_CTX 的构建可以使用现有 offload 路径，但活动连接的 SSL 不转交 CPU pool 执行。重载完成全部解析和校验后一次性发布，任何一步失败都保留旧版本。

入站连接在接收/握手时固定配置代次，不能因为 keep-alive 上下一个请求取了新 ConfigSnapshot 就更换该 TCP 连接的 TLS 身份。新连接用新证书，旧连接继续旧会话到结束。

上游连接池按 endpoint、TLS profile、预期身份/SNI、ALPN 和配置代次隔离；信任或身份改变后不从旧池取新请求，旧在途连接退出后回收。不能把发往不同名称的连接按同一 IP:port 混池。

第一版 libcrypto/provider 使用稳定进程生命周期，不为每个 profile 动态卸载。若未来增加自定义 `OSSL_LIB_CTX`，必须另外处理曾使用它的各 OS worker 的线程资源清理；shared_ptr 只能解决对象引用，不能替代 OpenSSL 的 thread-stop 协调。

## 8. deadline、取消、关闭与复用

### 8.1 deadline 和停止

握手使用从开始计算的绝对截止时间，不能每次 WANT 后重置完整超时。上游握手受剩余 total deadline 约束，同时具有独立握手上限；不改变现有 connect/read/write 超时含义并声称自动获得完整请求绝对截止。

已有 raw socket per-I/O timeout 不能全部原样用于常驻接收泵：辅助 recv 空等超时不一定代表当前业务读超时。驱动依据在途操作和 pool idle 的期限决定是否取消，定时事件只通知状态机；不能从定时器回调中直接调用 SSL。写和队列等待同样受操作截止约束。

取消顺序：标记状态并拒绝新 app 操作，通知控制等待，取消/关闭底层 socket 唤醒网络泵，在不 yield 的计算步骤返回后终止推进，向所有等待者交付结果，等待辅助任务退出，最后释放 SSL/BIO/配置引用。

`TaskScope::requestClose` 本身不取消 socket 等待，`join` 本身没有期限。先建立网络取消与所有等待的退出路径，再 join；不持 pool/config/引擎锁等待，不在辅助任务内部等待自己。辅助任务捕获共享状态，不能捕获会提前销毁的裸 `this`。

### 8.2 正常关闭与中止

提供显式有期限的优雅关闭入口，安排在正常拥有者流程中；`Stream::close()` 和析构不执行等待对端的握手循环。close 请求中止、取消底层等待并最终安全回收，析构不抛异常、不无限等待。

正常关闭先完成已经承诺的应用写入，推进 `SSL_shutdown`，发送 close_notify 并按有限政策等待对端；首次返回 0 只是尚未完成。观察到收到通知、发出通知、密文实际发送完成三个不同状态，不能 SSL 返回成功就忽略输出队列。

致命 TLS 错误、取消或 deadline 到期走中止，不对失败 SSL 再做普通 shutdown。必须放弃时由 Bronx 关闭 TCP；日志区分正常 TLS 关闭、超时中止、截断和传输错误。不通过 quiet shutdown 或设置 shutdown 标志伪装协议完成。

### 8.3 WS 隧道与半关闭

WS Upgrade 前后仍复用同一个 Stream。InBuf 中握手头后的字节已经是明文，直接交应用隧道；TLS 接收队列中的密文仍由原 TLS 驱动处理。不能重新建立 SSL、丢预读字节或把密文交给 WS 泵。

明文端保留现有 TCP 半关闭。TLS 端先排完已接受的应用数据，再由驱动发关闭通知，不能直接 shutdown 底层写端跳过 TLS。TLS 1.3 允许两个方向分别关闭；TLS 1.2 收到 close_notify 后的协议收尾约束不同，不能承诺与 TCP 无期限双向半关闭完全等价。

初版 TLS 隧道采用有限收尾窗口：某方向结束后排空已接受数据、推进相应关闭并在关闭 deadline 内回收；TLS 1.3 在合法状态下继续接收反方向剩余数据，TLS 1.2 按协议完成整体关闭。测试和交接明确该差异。若业务必须保持完整 TCP 半关闭语义，TLS 1.2 隧道不能直接宣称满足，需要另定政策或限制相关隧道使用 TLS 1.3。

### 8.4 连接池

归还池的前提包括 HTTP 消息完整/精确定界、无未消费明文/HTTP 预读、无逻辑待写和未发送密文、没有关闭/取消/错误、profile 代次匹配，并完成请求侧写出。Beast 消息完成状态与 TLS 驱动状态共同判断，不用单一 `SSL_pending` 或 `MSG_PEEK` 决定。

空闲 TLS 连接保留完整驱动，允许有限处理票据和 KeyUpdate；若出现非预期应用明文、close_notify、错误或 idle 超时就剔除。池内状态与取出动作同步，取出后仍可能发生对端关闭，继续沿用原有安全重试条件，不能承诺一次检查排除所有关闭竞争。

池销毁/快照退役时先摘下连接、在锁外取消驱动并等任务退出，不让后台泵逃逸到 manager 退出之后。TLS 握手失败后的换连接重试也不扩大 HTTP 请求重放权限，流式 body 已消费后不能自动重发。

## 9. 依赖与构建适配

当前顶层 [CMakeLists.txt](CMakeLists.txt) 已 find OpenSSL，`bronx_core` 同时供 JWT 和各产品使用。实施时统一 OpenSSL 3.5 的头文件、libssl、libcrypto、provider 和运行时加载路径，不能让 TLS 静态带一份 libcrypto、JWT 又动态用另一份。

P0 固定维护中的具体修补版，记录发行来源、校验值、编译选项、provider、平台与部署方式；不将浮动 `openssl-3.5` 分支当发行锁定。CMake 检查版本和 prefix，运行测试确认实际加载版本/路径，不能只看命令行 openssl 的版本。

现有 `target_link_libraries(bronx_core ...)` 使用 plain signature；迁移到 `OpenSSL::SSL/OpenSSL::Crypto` 时保持同一 target 的调用形式一致，不能混用 plain/keyword signature。不顺便重构其他依赖。

[src/bronx/CMakeLists.txt](src/bronx/CMakeLists.txt) 已收集 net/src，新增文件后重新 configure；测试按现有各目录显式清单登记。普通、优化、sanitizer 构建使用同一套 OpenSSL 前缀。源码预构建/安装依赖放独立前缀，不覆盖系统 OpenSSL 来完成开发验证。

不启用 kTLS/SSL_sendfile、QUIC、DTLS、硬件异步 provider 或可选内部线程池。TLS 内存模式不依赖它们；系统 OpenSSL 的其他构建能力是否存在与本适配是否启用分开记录。

## 10. 实施阶段与退出条件

| 阶段 | 工作 | 进入下一阶段的条件 |
| --- | --- | --- |
| P0：版本与边界 | 锁定 OpenSSL 3.5 修补版，统一 JWT/运行时依赖，整理 TLS 配置/错误合同，复核默认 provider 和初始化行为 | 普通构建版本一致；本计划第 3 节接缝在目标版本重新核对，无需内核/OpenSSL 源码补丁 |
| P1：纯内存引擎 | 实现 BxTls/不可变配置、有限 BIO pair、错误短步骤、握手/记录/关闭；不接 socket | 纯内存测试通过，能制造 WANT 与截断，借用指针不跨 yield，调用引擎没有网络 I/O |
| P2：Stream 驱动 | 实现单引擎拥有者、收发泵、通知/背压、Stream 返回与取消；结合真实 BxIoManager | 实际 worker 迁移、双向同时传输、小缓冲和取消竞争通过，deadline 内退出且无遗留 Fiber/fd |
| P3：网关入口 | Beast 边界稳定后适配 InBuf/BodyReader/SendAll/连接，加入原生 HTTPS 配置与证书快照 | HTTP 明文入口回归通过；HTTPS 业务和证书重载通过，旧连接稳定、新连接取新配置 |
| P4：上游与池 | 适配 acquire/release、新连接握手、TLS 身份、健康检查、pool 代次与错误统计 | 证书负例正确失败，健康检查同政策；控制消息不误判，脏连接不复用，原重试权限保持 |
| P5：隧道与停止 | 适配 WS 双泵、预读、半关闭政策、产品 drain/stop 与池退役 | 四种明文/TLS 两侧组合通过，双向不互锁，所有关闭/取消都有确定退出路径 |
| P6：收尾 | 完成优化/sanitizer/进程回归与部署依赖说明，更新计划状态和交接 | 第 11/12 节验收完成；明确实际测试、未跑项、运行依赖和剩余限制，不引用过期压测 |

每阶段只扩大必要范围，不为提前通过后续阶段创建第二套 HTTP 状态机、TLS 内核 hook、全局 allocator 或通用 transport 插件系统。发现确实需要修改调度/上下文时，先提供可复现的真实冲突，再单独决定，不把猜测当作必需改动。

## 11. 测试与验收

### 11.1 新增与复用的测试范围

以下新 target 是计划新增，当前不存在，不能把命令写成已执行通过：

| 测试位置 | 验证内容 |
| --- | --- |
| 新增 `test/bronx/test_tls.cpp`，target `test_tls` | 内存客户端/服务端，TLS 1.2/1.3，小 BIO/任意分片，正确验证，大于多块的明文，WANT 与原写重试，控制记录，正常关闭与截断，无 socket |
| 新增 `test/bronx/test_tls_stream.cpp`，target `test_tls_stream` | 真实 socket、BxIoManager、收发泵；并发读写、背压、EOF、超时、取消、对象释放，ByteArray 和短写语义 |
| 新增 `test/gateway/test_gw_tls.cpp`，target `test_gw_tls` | HTTPS 入站/上游、校验负例、健康检查、pool、WS、快照切换，检查 HTTP 两方向和 TLS 边界 |
| 新增 `test/api_gw/test_api_gw_tls.cpp`，target `test_api_gw_tls` | 隔离真实 gw 产品进程：启动、证书轮换、失败重载、在途连接、stop/drain、依赖与日志；仿照现有 harness 显式依赖产品二进制 |
| 复用现有测试 | socket/Stream、Fiber errno/迁移、取消与 drain、网关代理/池/重载、产品生命周期及 ipban 回归；不创建大量只重复 getter/包装实现的测试 |

测试证书由 libcrypto 在隔离 `/tmp` 夹具生成，包含 DNS/IP SAN、临时 CA 和正/负例；不读取产品私钥，不依赖外部 HTTP 工具或公网。检查不信任 CA、错误主机/IP、过期/未生效证书、错误用途/链、ALPN 不匹配、原始 FIN 截断和无响应 peer。记录测试时钟与证书期限，避免测试证书自然过期使结果失真。

协程专项必须在真实 `BxFiber/BxScheduler/BxIoManager` 下运行，并确认 work stealing 实际发生 worker 迁移。交错多条 TLS 连接与 JWT 操作，在计算步骤之间故意污染 ERR 队列；验证不读串错误且 raw errno/网络 Fiber 错误正确传递。禁止只以“开了两个线程”或原始 BxCtx 探针代表真实调度集成。

同连接专项覆盖双向同时写、读端挂起时反向写、发送队列满、接收队列满、写 pending 时取消、密文部分发送后失败、WANT_READ 带待发输出、KeyUpdate/票据、close_notify 与仍有明文、超时和停止并发。内存有界、无丢失唤醒、无跨等待持锁、无 use-after-free 是 P2 的进入门槛。

网关专项覆盖请求头完整交业务/body 流式、chunked 与 gzip 字节保持、SSE、大 body、连续 keep-alive、两侧明文/TLS 四种组合、WS 握手后同包预读、上游同 IP 不同身份不混池、信任重载池隔离、坏证书健康失败与 stop 退出。HTTP 协议细项复用 Beast 迁移测试，不重新造一份测试协议实现。

### 11.2 实施后的命令入口

从根目录执行，先准备并指定 P0 固定的 OpenSSL 前缀。下面未填入前缀的命令假定工具链已能找到该版本；实际执行记录必须注明前缀和加载库路径。测试直接运行二进制，不使用 CTest。

现有回归 target 可以按需先验证基线：

```bash
cmake -S . -B build-bx-tests -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-tests --target \
  test_socket_stream_semantics test_fiber_errno test_fiber_migration \
  test_iomanager_cancel test_iomanager_drain test_tcp_server_lifecycle \
  test_gw_proxy test_gw_pool test_gw_reload_offload \
  test_api_gw_process test_api_gw_chain test_api_gw_lifecycle \
  test_api_gw_journey test_ipban_resync --parallel 4
./build-bx-tests/test/bronx/test_socket_stream_semantics
./build-bx-tests/test/gateway/test_gw_proxy
./build-bx-tests/test/ipban/test_ipban_resync
```

上述其余构建 target 也逐项直接运行并记录退出码。下列命令仅在 P1–P6 添加了对应 target 后执行：

```bash
cmake --build build-bx-tests --target \
  test_tls test_tls_stream test_gw_tls test_api_gw_tls --parallel 4
./build-bx-tests/test/bronx/test_tls
./build-bx-tests/test/bronx/test_tls_stream
./build-bx-tests/test/gateway/test_gw_tls
./build-bx-tests/test/api_gw/test_api_gw_tls
```

另建优化构建重跑关键用例，检查不可内联错误采集边界，不能只用 Debug 通过代表发布构建通过。sanitizer 使用独立输出目录：

```bash
cmake -S . -B build-bx-asan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=address,undefined
cmake --build build-bx-asan --target test_tls test_tls_stream test_gw_tls --parallel 4

cmake -S . -B build-bx-tsan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=thread
cmake --build build-bx-tsan --target test_tls_stream test_gw_tls --parallel 4
```

分别执行对应构建树的测试，记录协程 sanitizer 支持、第三方库是否带插桩和诊断边界；不能以未插桩 OpenSSL 的一次 TSan 通过证明其全部内部无竞态，也不能因为有栈协程就整体跳过工具。

在最终依赖和实际部署架构上分阶段跟踪系统调用：初始化、预载、握手、应用读写、重播种与关闭分别记录；确认没有 OpenSSL 网络 I/O，配置/证书路径只在允许阶段读取。时间可能经 vDSO，不以 strace 没看到就断言未取时间。出现 getrandom/getpid/futex 不自动判失败，应核对是否属于已接受的运行依赖。

进程测试沿用动态 loopback 端口、独立 `/tmp/bronx_api_gw_*` 根、唯一 UDS、RAII 与 deadline 清理，输出 child 诊断。不要修改 `api_gw/bin/*.yml`、产品 DB 或 Demo 运行目录。这里不安排历史压测复跑，正确性回归不等于容量结论。

### 11.3 最终检查清单

- [ ] 固定的 OpenSSL 3.5 修补版、头/库/provider/JWT 一致，记录实际运行加载路径。
- [ ] OpenSSL 只使用内存 BIO；无 fd/socket BIO、回调网络等待、SSL_MODE_ASYNC 或 kTLS 旁路。
- [ ] 操作/errno/ERR 分类和复制在同一个不 yield 的边界内；线程局部借用资源不跨步骤缓存。
- [ ] 同 SSL 唯一执行者，双向读写不互锁；pending write 与所有队列/字节预算可验证。
- [ ] Stream 返回明文字节，短写/ByteArray/错误传递符合当前合同；成功不只代表进入用户队列。
- [ ] 入站/上游/健康检查/池/WS 均已适配；原生 https 来源可信，SNI、名称、链、ALPN 验证完整。
- [ ] deadline、取消、正常关闭、截断和 stop/drain 可退出；辅助 Fiber 先退出再释放 SSL。
- [ ] 配置快照不可变、在途连接保活、池代次隔离，无动态全局 cleanup 或活动 SSL_CTX 原地修改。
- [ ] 明文入口、产品生命周期、ipban 回归通过，记录 work stealing 下的优化构建和 sanitizer 结果。
- [ ] 第 12 节风格审查通过；交接区分改动、已跑测试、运行/部署状态、未跑项与半关闭等剩余限制。

## 12. 代码风格与组织要求（必须遵守）

实现前先读相邻的 `stream.h`、`sock_stream.h/.cpp`、`net_socket.h/.cpp`、`fiber_queue.h`，以及要修改的 gateway 文件。现有实现决定风格，第三方样例和本文示意名不作为全仓改名依据。

| 项目 | 约束 |
| --- | --- |
| 语言/namespace | C++20；net 使用 bronx，网关使用 bronx::gateway，ipban 沿用 bronx::ipban，不建立第二套根 namespace |
| 文件 | net 的 include/ 与 src/ 对应组织，新增短名 tls.h/.cpp、tls_stream.h/.cpp；网关继续原目录，不创建 Engine/Transport/Adapter 平行目录树 |
| 类型 | net 沿用 Bx 前缀，使用 BxTls/BxTlsStream 等短名；保留 Stream、GatewayConnection、BodyReader、ReqCtx、AcqConn、ConnectionPool，不批量换成第三方类型 |
| 函数 | 对齐所在文件的 read/write/close、readChunk、sendAll、tryAcquire、局部 sendAll/recv_some 等现有写法；新增接口短且含义明确，不为统一风格重命名旧 helper |
| 变量/成员 | net 新成员参照 socket_、ownner_ 等后缀风格；gateway 沿用 m_ 与现有结构字段风格。局部用 tls、buf、sock、used、due 等短名，不跨模块强行统一 |
| 所有权/实现 | 用现有 shared_ptr/unique_ptr/RAII 组织，OpenSSL 类型优先藏在 .cpp；必要的私有连接状态留在 TLS 实现，不扩散到 middleware 公共接口 |
| 错误/控制流 | 沿用早返回与现有错误字段/枚举组织；保留 UpRet、RespState、统计 mark-once 逻辑，不另建平行异常框架 |
| 注释/格式 | 短注释解释不 yield、重试缓冲和生命周期等非直观合同，修正旧注释；按邻近缩进、括号、include 顺序，不全仓格式化 |
| 测试 | 沿用当前直接 executable、helper 和有效断言；新增 target 登记现有清单，不引入测试框架或外部 HTTP 工具 |
| 范围 | 不顺手修 ownner_ 拼写、重组目录、泛化全部网络类、改 allocator、调度器或汇编；任何额外变更必须有直接证据和定向回归 |

审查必须专门查看 diff 中是否混入无关命名、函数拆分、include 整理、格式化或内核修改。风格一致性属于交付条件，不能以“OpenSSL 示例这样写”代替项目规范。

## 13. 已有证据、未验证部分与参考

本计划完成当前调用链、构建入口与接入边界核查；尚未新增 TLS 类型或测试 target，没有执行本计划中的产品构建、完整调度器集成、sanitizer 或部署。

本会话此前在 Linux AArch64、GCC 13.3、系统 OpenSSL 3.0.13 上做过独立探针：

- 错误队列负向用例证明，在 SSL 操作与错误分类之间插入别的 OpenSSL 操作，或跨线程取错误，会真实改变分类；这不是正确调用时 OpenSSL 自己犯错。
- thread-default context 探针证明同 worker 共享覆盖，其他 worker 不自动继承；支持不按连接修改线程默认环境的决定。
- 使用当前真实 `BxCtx` 与 `ctx_a64.S`，由两个持久线程受控交替恢复同一条栈：443 次切换，155 次 WANT_WRITE，65,539 字节数据一致，覆盖 WANT_READ 带输出、KeyUpdate、正常/截断关闭与错误重试负例。
- 分阶段系统调用观测中，未出现 OpenSSL 网络调用；初始化包含配置读取、随机数、PID 与 futex WAKE，准备后的握手观察到 PID 调用，一次应用数据/关闭区间未观察到系统调用。单次观测不保证未来零调用，futex WAKE 也不是锁已阻塞的证据。

这些探针没有包含真实 BxFiber/BxScheduler/BxIoManager、socket hook、生产 WS、连接池或完整产品生命周期，也没有 sanitizer 或容量验证。上游源码核查针对 `openssl-3.5` 分支快照，未构建最终锁定的 3.5 修补版。探针保存在临时目录，不作为仓库测试依赖；P1/P2 要把必要断言落入正式测试。

官方依据与项目入口：

- [OpenSSL 版本政策](https://openssl-library.org/policies/releasestrat/)
- [内存 BIO pair](https://docs.openssl.org/3.5/man3/BIO_s_bio/)
- [SSL_get_error](https://docs.openssl.org/3.5/man3/SSL_get_error/)、[ERR_get_error](https://docs.openssl.org/3.5/man3/ERR_get_error/)
- [SSL_read](https://docs.openssl.org/3.5/man3/SSL_read/)、[SSL_write](https://docs.openssl.org/3.5/man3/SSL_write/)、[SSL_shutdown](https://docs.openssl.org/3.5/man3/SSL_shutdown/)
- [线程安全与对象共享](https://docs.openssl.org/3.5/man7/openssl-threads/)、[ASYNC_start_job](https://docs.openssl.org/3.5/man3/ASYNC_start_job/)
- [OSSL_LIB_CTX](https://docs.openssl.org/3.5/man3/OSSL_LIB_CTX/)、[OPENSSL_init_crypto](https://docs.openssl.org/3.5/man3/OPENSSL_init_crypto/)
- [信任根加载与懒加载区别](https://docs.openssl.org/3.5/man3/SSL_CTX_load_verify_locations/)、[SSL_set1_host](https://docs.openssl.org/3.5/man3/SSL_set1_host/)
- [Beast 迁移计划](BEAST_MIGRATION_PLAN.md)、[当前开发资料](docs/current/README.md)、[开发测试入口](docs/current/TESTING.md)

后续实现先更新阶段状态和最终依赖版本，再附实际执行结果。计划、前期探针、正式集成测试和已部署行为分别记录，不能将“设计可行”写成“产品已接入”。
