# SSE 支持完善计划

日期：2026-11-27。
状态：当前开发计划，尚未实施；源码基线 `d7b470e`。沿用 [Beast 迁移计划](BEAST_MIGRATION_PLAN.md) 与 [OpenSSL TLS 计划](OPENSSL_TLS_PLAN.md) 的接口边界、代码风格和验证要求，不改写这两份计划。

## 1. 目标与范围

完善 SSE 透明代理，并提供 Bronx 本地生产 SSE 事件的最小接口。保留当前流式、有限缓冲、读写背压和中间件组织，不引入专用 SSE 库或另一套网络运行时。

分工保持明确：SSE 编码器把事件变成 UTF-8 文本；Beast 处理 HTTP 头、body 与 chunked；OpenSSL 处理 TLS；Bronx 驱动 I/O、等待、deadline 和取消。SSE 编码器只做内存计算，不接 socket/Stream，不 yield。默认 new/malloc 可用，不改分配器或调度内核。

透明代理不解析、不重组 SSE 事件，不等待完整事件或完整响应才转发。本地发送实现事件编码、心跳和结束；事件过滤、token 统计、历史存储与重放不在初版范围内。既有鉴权、CORS、路由、准入和上游治理继续有效，不因流式响应跳过。

本轮只写计划，不改 C++、CMake、业务 YAML、数据库或 Demo；不安排历史压测复跑。

## 2. 当前基础与已确认的接缝

| 位置 | 当前事实 | 适配决定 |
| --- | --- | --- |
| [upstream.cpp](src/gateway/upstream.cpp) | 先发响应头，再逐块读写 body，已有基本背压；按 Content-Type 前缀判断 SSE | 保留透明转发；按去除参数后的完整媒体类型、不区分大小写识别，拒绝把 text/event-streaming 误认成 SSE |
| [body.cpp](src/gateway/body.cpp)、[conn.cpp](src/gateway/conn.cpp) | BodyReader 可流式产出；sendBodyChunk 实际原样发送，编码在调用方 | 按 Beast 计划改为同一 HttpWriter 编码一次；SSE 层只提供原始文本，不能重复 chunked 编码 |
| upstream.cpp 的 deadline | 头阶段使用 total_ms，读完头后改为 read_ms，body 不继续检查 total deadline | 明确 SSE 的建流截止、读空闲、写超时与最大寿命，不把当前行为描述成整个流有 total_ms 约束 |
| upstream.cpp 的计数 | SSE 收到头时提前记上游结果，后续断流仍可保留 upstream_ok | 保留既有首部/熔断记账一次，新增流结束原因；不重复记同一个 UpRet，也不把建流成功当流完整完成 |
| 上游等待与连接停止 | 客户端断开时，转发 Fiber 可能仍等上游 recv；server 关闭客户端 fd 不会自动取消另一个上游 fd | 增加请求级取消联动，主动唤醒/关闭相关上游等待，见第 5 节 |
| [tuili.h](src/gateway/include/tuili.h) | StreamFilter 只是预留接口，尚未挂入转发循环 | 不宣称已有事件过滤；不将 onChunk 的传输块当作完整 SSE 事件，不为本轮扩展推理业务 |
| [router.h](src/gateway/include/router.h)、[conf.cpp](src/gateway/conf.cpp) | 没有 SSE 专用路由政策 | 增加小型可选配置，默认保持既有路由行为，配置随不可变快照发布 |
| [Demo Nginx](demo/nginx/gw.conf) | 已设置 proxy_buffering off | 本地 SSE 输出禁缓冲提示；部署说明同时检查外层代理，不把 Demo 配置当作所有环境保证 |

此前本会话已用当前完整 bronx_core、真实 BxIoManager(3) 和动态 loopback socket 做隔离探针：首事件先到客户端，第二条约 151 ms 后到达，超过设置的 total_ms=50；read_ms=120 时约 122 ms 空闲断流且上游 OK 仍为 1；客户端 RST 后约等到 read_ms=800 才释放上游。它们证明当前基础和缺口，不是容量或延迟保证，也未覆盖 Beast/TLS 新实现。

## 3. 代理行为与 HTTP 边界

- 成功的 `200 + text/event-stream` 响应进入 SSE 长流政策；非 200 保留真实状态及普通错误处理，HEAD/204 等无 body 响应不启动事件流。不改写失败响应以迎合浏览器 EventSource。
- 先及时提交响应头，之后有 body 字节就推进发送；不按固定数量事件攒批、不收完整个 body。HTTP chunk、recv 块和 SSE 事件无需对应，UTF-8 字符或一条事件可以跨任意传输块。
- 保留 Content-Type、Cache-Control、Last-Event-ID 等端到端语义，照常剥逐跳头；HTTP 分帧、HTTP/1.0 关闭定界、正常结束与截断统一按 Beast 计划执行。
- 代理不注入心跳、不添加 `[DONE]`、不自动解析 JSON。上游若返回 gzip，保持压缩字节及 Content-Encoding，不往压缩流中插事件。后续事件过滤若需解压，应另行设计。
- 本地 SSE 默认发送 `Content-Type: text/event-stream; charset=utf-8`、`Cache-Control: no-cache, no-transform` 和 `X-Accel-Buffering: no`；不设置虚假的 Content-Length，使用已有 HTTP writer 选择合法分帧。代理响应是否补禁缓冲头由显式 SSE 路由政策决定，不任意覆盖上游缓存政策。
- 不引入压缩/聚合缓冲；经 TLS 时每次明文写仍遵守 TLS 计划的发送完成合同。及时写出代表提交到底层传输，不承诺浏览器或外部代理立即调度事件。

客户端负责重连；Last-Event-ID 透传，上游业务决定是否保留历史并按 id 重放。网关不自动重放已经部分发送的流，也不承诺恰好一次投递。浏览器 EventSource 的 GET/鉴权限制与 POST + fetch 消费流分别说明，不为支持某个客户端放宽当前认证规则。

## 4. 本地事件发送与配置

新增短文件 `src/gateway/include/sse.h`、`src/gateway/sse.cpp`，在 `bronx::gateway` 内组织 `SseEvent` 和纯内存 `SseWriter`。不引入平行 Server/Session/Transport 层；发送入口继续通过 GatewayConnection/ReqCtx 和现有 HTTP writer。

编码契约：

- 支持 data、可选 event/id/retry 和注释心跳，以空行结束事件；data 多行逐行加 `data:`，正确处理输入 CRLF/CR/LF。空 data 与没有 data 的控制字段明确区分。
- 输入要求合法 UTF-8；event/id 禁止 CR/LF，id 禁止 NUL；retry 为检查溢出的非负毫秒整数。区分“不发送 id”与“发送空 id 重置”。编码失败不输出半条事件。
- 在构造输出前检查原文与编码后长度、整数相加和预算。编码异常转换为本地错误，不把它冒充客户端 HTTP 格式错误。
- HTTP 头成功发送后统一更新 `ReqCtx` 的 handled/response/RespState::STREAM 和连接响应状态；每条事件只写 body。正常 finish 只结束 HTTP 消息一次，不把 `[DONE]` 当 SSE 标准结束标志。

建议路由增加可选 `sse` 配置；以下是待实现字段，不是当前已有 YAML：

| 字段/预算 | 语义与初版默认 |
| --- | --- |
| read_idle_ms | 代理流的上游读取空闲超时；未配置继承现有上游 read_ms，不把已有默认 30 秒误当最大寿命 |
| write_ms | 下游一次有界写的总截止；未配置沿用现有发送政策，不能每次短写重新获得完整预算 |
| max_ms | 建流成功后的最大寿命；0 表示不额外限制，正值使用绝对截止，不被心跳重置 |
| heartbeat_ms | 仅本地生产者使用，默认 15 秒，0 关闭；代理流由上游负责心跳 |
| max_event_bytes / queue_bytes | 本地单事件编码后上限与每连接排队字节上限，初版默认 64 KiB / 256 KiB；允许显式调整，检查上限关系与溢出 |
| 禁缓冲政策 | 显式 SSE 路由允许补 X-Accel-Buffering: no；未声明的普通响应保持原政策 |

建立 TCP/TLS、上传请求及等待响应头仍受既有建流阶段 deadline 约束；只在合法 SSE 响应建立后切换长流政策。普通响应的 total deadline 是否另需修正，不借本任务顺手扩大范围。

本地 handler Fiber 持有发送状态，异步生产者只持有可关闭的队列句柄，不保存栈上 GatewayConnection/ReqCtx 裸指针。复用现有 BxFiberQueue/FiberCondition；队列按元素数和字节数双重限额，满时按期限背压，失败明确通知生产者，不静默丢事件，也不让慢订阅者阻塞所有订阅者。

心跳定时器只设置待发送状态并唤醒拥有者，不在回调内抢写 socket。事件、心跳与 finish 由同一拥有者串行发送；流取消关闭队列、唤醒等待生产者，并在任务退出后释放状态。透明代理不增加这条事件队列，继续逐块读写。

## 5. 取消、关闭与统计

在连接/请求内增加最小的共享取消状态，关联本次上游占用、本地生产队列及定时器。显式取消、server stop/drain、致命下游错误、读/写超时和最大寿命到期都收敛到一个幂等终止入口：先拒绝新写入，取消/关闭对应上游等待并唤醒队列，拥有者退出，最后归还占用和清理定时器。异常/取消连接不入池，不在析构或持锁期间等待。

明文代理在请求 body 已消费完成后，可以用现有 reactor 的短回调监测下游致命错误；回调只探测状态、发取消信号，不消费请求/后续请求字节。数据尚待业务读取时不能反复重挂可读事件造成空转，也不能和现有同 fd/方向的 waiter 竞争。活动注册有 RAII、注销和取消代次，避免关闭及 fd 复用后误取消新连接。

RST、明确写失败和本地关闭应及时取消上游，不能再等待整个上游 read_idle_ms。**TCP 单向 FIN 只表示读半关闭，不能直接认定客户端不再接收响应**；无法确认为放弃接收时，保留合法响应发送，由后续写结果和有限超时回收，不承诺任何 FIN 都能立即判断。遇到预读/流水线数据时保留原数据与有界等待，不为监测而吞字节。若现有事件 API 确实无法表达必要的关闭订阅，先落复现和定向测试，再做局部适配，不借 SSE 重写 reactor。

TLS 连接复用 TLS Stream 已有的关闭/错误通知和唯一接收驱动，不另建 raw recv 监视器，不直接操作 SSL。stop/drain 必须向请求取消状态传播，不能仅关闭下游 fd 后认为阻塞在上游的 Fiber 已退出。

响应尚未提交时按现有 HTTP 错误口径处理；200/响应体已经发出后，失败只终止流并记录原因，不追加第二个 HTTP 错误响应，不伪造正常 chunked 结束。只有业务另有明确约定，才允许发送应用级 error 事件。HTTP 正常结束仅代表传输完成，不自动证明上游业务成功。

保留既有 UpRet/熔断 mark-once 语义，增加有限原因的流计数：已建立、当前活跃、正常结束、上游错误、下游断开、读/写超时、寿命到期和停机。另记录响应头耗时、首段有效 body 耗时及流存活时长；透明代理不解析事件，所以不能将首段 body 冒称首条完整事件，事件级耗时在本地生产者/测试客户端观察。指标标签不加入 event id、连接 id 等无界值。

长流持续占用上游 inflight 与配置快照，这是活动连接的真实资源。reload 后在途流继续旧快照，新请求取新快照；不强行把正在写的 HTTP/TLS 对象换配置。资源上限继续受 maxConnections/max_inflight 及字节预算约束。

## 6. 实施顺序与验收

| 阶段 | 工作与退出条件 |
| --- | --- |
| P0：冻结合同 | 明确第 3–5 节的配置默认、关闭原因和超时语义；保留当前探针行为作为基线，核对普通请求不被误认成 SSE |
| P1：本地编码/发送 | 实现 sse.h/.cpp、单拥有者发送、有界队列与心跳；纯内存编码及本地真实连接用例通过，正常 finish 恰好一次 |
| P2：代理与取消 | 在 Beast 流式边界稳定后接入 SSE 政策，修复取消联动和结束统计；首事件及时到达、慢端背压、RST/stop 取消通过 |
| P3：TLS 与收尾 | TLS Stream 可用后验证相同行为、reload 与关闭；完成既有回归、优化/sanitizer 检查和开发说明，不以旧压测或 Demo 数行代替验收 |

纯编码和当前明文取消问题可以先独立验证，最终生产路径复用两份既定计划的 HTTP/Stream 接口；不得为 SSE 长期维护另一套 HTTP parser、chunked 编码器或 SSL 驱动。

测试优先扩展现有 `test_gw_proxy`、`test_gw_body`、`test_gw_boundary`、`test_gw_reload_offload`；新增一个有明确目的的 `test/gateway/test_gw_sse.cpp` / `test_gw_sse`，当前尚不存在。测试必须覆盖：

| 类别 | 必须证明 |
| --- | --- |
| 编码 | 多行/空 data、空 id 重置、retry/UTF-8/换行校验、事件上限与编码错误，失败不输出半条事件 |
| 真流式 | 上游等客户端收到第一条才发第二条；事件跨块、多事件同块、UTF-8 跨块，不能只收完整响应后数行 |
| HTTP | 精确媒体类型匹配、非 200/HEAD/204、chunked/关闭定界、HTTP/1.0、未读请求 body、Last-Event-ID 与响应头保持 |
| 超时/心跳 | 建流截止、持续有数据超过 total_ms、读空闲、慢端写超时、可选 max_ms；心跳不重置最大寿命 |
| 生命周期 | RST/显式取消/stop 在上游空闲时及时释放；合法写半关闭仍可接收响应，预读数据不被监测器吞掉，无重复 waiter/丢失唤醒 |
| 资源/统计 | 慢订阅者不无限积压，队列关闭唤醒生产者；错误不入池、占用归零、UpRet 不重复记账，断流有独立原因 |
| 兼容 | reload 中长流继续旧快照，gzip 透明传输；两种调度模式和明文/TLS 两侧组合，取消后无残留 Fiber/fd/定时器 |

新增 target 登记现有 [测试清单](test/gateway/CMakeLists.txt)，不引入新测试框架。添加之后直接运行，不能将下列未来命令记成已通过：

```bash
cmake -S . -B build-bx-tests -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-tests --target test_gw_sse test_gw_proxy test_gw_body test_gw_boundary test_gw_reload_offload --parallel 4
./build-bx-tests/test/gateway/test_gw_sse
./build-bx-tests/test/gateway/test_gw_proxy
```

其余构建 target 逐项执行；关键用例另跑优化构建、独立 ASan/UBSan 和 TSan 构建，按前两份计划记录协程/第三方库插桩边界。产品回归复用现有 `test_api_gw_process`、`test_api_gw_lifecycle`、`test_api_gw_journey` 与 `test_ipban_resync`，不新增压测任务。

新用例使用动态 loopback 端口、独立 `/tmp` 状态、deadline 和 RAII 清理；正式进程测试复用隔离 harness，不用外部 HTTP 工具，不修改产品 YAML/DB 或 Demo 运行目录。Nginx/浏览器端到端行为单列验证范围，不能由直接 socket 通过代替。

## 7. 代码风格与组织要求（必须遵守）

实现先对照 `conn.cpp`、`upstream.cpp`、`body.cpp`、`ctx.h`、`router.h` 及相邻测试。C++20、`bronx::gateway`、现有 include/ 与 .cpp 组织保持一致；新增短名 sse.h/.cpp、SseEvent/SseWriter，gateway 成员沿用 m_，局部用 ctx、buf、evt、used、due 等短名，函数贴近 readChunk/sendBodyChunk/finish 等所在文件写法。

保留早返回、RAII、现有错误/统计和中间件顺序；私有 helper 留相邻 .cpp。注释简短，只解释协议边界、所有权和非直观分支；修正过时注释，不全仓格式化，不顺手重命名、拆目录或统一其他模块风格。net 如确需局部改动，沿用其 Bx 前缀和成员后缀，不把 gateway 风格带入 core。

SSE 编码不 I/O/yield；HTTP/TLS 计算步骤继续遵守原合同。捕获异常后先退出 catch，再执行可能等待的动作；不为 SSE 增加全局分配器、内核 hook 或 OS 工作线程。风格一致性、无关 diff 检查和定向回归都是交付条件。

## 8. 完成口径

- [ ] 透明代理持续流式，本地事件发送/心跳/finish 可用，事件格式与 HTTP/TLS 分帧职责清楚。
- [ ] 超时政策明确；已知取消及时联动上游，合法半关闭不误断，队列/任务/定时器均能退出。
- [ ] 首部成功与流结束质量分开统计，失败不补第二个响应、不伪造完整结束、不复用错误连接。
- [ ] 两份既定计划接缝和第 7 节风格要求通过审查，已有 HTTP/产品/ipban 行为完成相关回归。
- [ ] 交接分别列实现改动、实际测试、未跑项、部署状态和剩余限制；不将前期探针或计划写成已经完成集成。

本轮仅新增本文，做文档一致性检查；第 6 节实现、正式回归、sanitizer 与部署均尚未执行。前期探针结果已在第 2 节保留，正式测试不得依赖临时目录中的探针文件。
