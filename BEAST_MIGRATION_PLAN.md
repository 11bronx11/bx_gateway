# Bronx HTTP/1.1 子系统升级计划

更新于 2026-12-01。设计以 `beta` 分支 `21a248b` 为基线。实施前基线为 `03d4850` 加当时工作树的 TLS 改动。迁移结果见第 13 节，SSE 见第 12 节。[TLS 子系统升级计划](<Bronx TLS 子系统升级计划（2026-12-01）.md>) · [TLS 子系统详细设计](<Bronx TLS 子系统详细设计（2026-12-01）.md>)

## 1. 目标与已经确定的方向

用 Boost.Beast 替换现有 Mongrel/Ragel 解析器，以及自行维护的 HTTP body 分帧和线上报文编码。
保留 Bronx 的 socket、hook、Fiber、reactor、超时、取消和连接生命周期。

采用 Beast 的缓冲区接口：输入内存字节，输出请求/响应信息、body 字节、消费量和错误；发送方向生成内存缓冲区。协议层不接收 fd 或 Stream，不执行网络 I/O，不等待事件，不主动 yield。

业务使用方式继续是：完整请求头交给现有 `ReqCtx`，body 通过 `BodyReader` 按需流式读取。Beast 提供协议状态机；Context、BodyReader 和连接驱动由本项目组织，不把 Beast 当作自动生成业务 Context 的 HTTP server。

本轮决定：

- HTTP/1.0、HTTP/1.1 解析与编码采用 Boost.Beast；以完整 Boost 1.92.0 正式版作为依赖基线，实施时核查该版本的后续修补情况并记录最终版本。
- 请求头、body、trailer 和消息结束共用同一条消息的 parser 状态。
- 使用 `buffer_body` 实现有限缓冲区的流式处理；业务不等待完整 body 到齐。
- 默认标准分配器可用，不以自定义 arena、全局替换 new/malloc 或内存池改造作为接入前提。
- 保留现有 `GwRequest`、`GwResponse`、`ReqCtx`、中间件顺序、路由与上游治理职责。
- 保持现有项目代码风格，具体约束见第 11 节，作为验收项。

首版交付 HTTP/1.0 兼容、HTTP/1.1、流式代理和 WebSocket 的 HTTP Upgrade。SSE 属于 HTTP 流式交付，gzip 保持端到端内容编码。HTTP/2、HTTP/3、压缩转换、WebSocket 帧处理和 CONNECT 各自独立立项。

### 网关子系统的职责

| 子系统 | 与 HTTP 的交接 |
| --- | --- |
| TLS | 入站在握手成功后交付明文 Stream，上游建连、重连和探活走同一 TLS 身份策略。HTTP 只交付明文和消息状态。 |
| 连接复用与超时 | 连接驱动管理准入、deadline、取消、drain，由 HTTP 提供精确定界、缓冲归属、提交及升级状态。上游池管理连接租约。 |
| 流量治理 | 按 HAProxy stick table 的思路，在网关实例维护有界内存表，用于 TCP peer 连接计数、新建连接和 TLS 握手速率、HTTP 请求限速及封禁。预握手按 TCP peer，HTTP 请求可沿可信代理策略确定 client。治理以 TCP 接入、握手准入、请求头完成为接点，分别计数和释放。表的限额、过期、淘汰与原 ipban 的退役独立设计。 |
| 服务治理 | 路由、负载均衡、健康检查、熔断、并发租约和重试归现有上游路径。解析结果和传输错误分别交给服务治理决策。 |
| 观测与控制配置 | 网关汇总有限分类的错误和阶段耗时。配置由现有快照发布，连接、请求和上游租约按第 10 节持有相应代次。 |

## 2. 当前实现与实际替换范围

下表记录迁移前的源码状态和替换范围。

| 位置 | 当前责任与接缝 | 本轮处理 |
| --- | --- | --- |
| [http_parse.h](src/gateway/include/http_parse.h)、[http_parse.cpp](src/gateway/http_parse.cpp) | 包装 Mongrel 请求/响应头解析，自行检查 CL/TE；请求头接口注释与完整头块调用方式存在差异 | 保留包装类，内部改用 Beast，补齐消息级状态和明确契约 |
| [body.h](src/gateway/include/body.h)、[body.cpp](src/gateway/body.cpp) | 手写 CL/chunked/until-close 解码与 chunked 编码；读取器直接补读 socket | 解码状态归 parser；BodyReader 保留外部 I/O 驱动和原有业务接口 |
| [http_msg.h](src/gateway/include/http_msg.h)、[http_msg.cpp](src/gateway/http_msg.cpp) | 头部对象，同时维护 map/list；`dumpHead()` 手拼报文 | 保留业务对象，线上编码改用 Beast；维护 map/list 的既有语义 |
| [conn.cpp](src/gateway/conn.cpp) | 头块收齐后创建局部 parser；另建 BodyReader；管理 keep-alive、drain 和响应 | 持有消息 parser，连通头和 body 生命周期；驱动输出编码器 |
| [upstream.cpp](src/gateway/upstream.cpp) | 构造上游请求、解析临时/最终响应、两侧 body 流式转发、重试与归还连接 | 两个方向均适配，不只替换客户端请求头 |
| [ws.cpp](src/gateway/include/middlewares/ws.cpp) | HTTP Upgrade 握手，之后双向原始字节泵 | 握手改用同一协议封装；保留握手校验、预读字节与双泵 |
| [admin.cpp](src/gateway/admin.cpp) | 使用 HttpReqParser，响应由 sendPlain 手拼；头部读取按次数停止 | 改用 Beast 封装解析/编码；明确字节上限，不改变管理动作 |
| [hub_http.cpp](src/ipban/hub_http.cpp) | 手工匹配请求首行、手拼 HTTP 响应 | 一并替换最小 HTTP 收发，保留 healthz/metrics 的业务和生命周期 |
| [src/gateway/CMakeLists.txt](src/gateway/CMakeLists.txt) | 显式收集 include/gw_parser 下的生成代码 | 最后移除旧 parser 源码收集，接入统一 Boost 头文件依赖 |
| [test/fuzz/](test/fuzz/) | 独立 Makefile 直接编译 Ragel 生成文件；harness 只接受完整头块 | 更新编译输入、版本检查与消息级 fuzz 契约，继续独立于框架 I/O |

Hub HTTP 只复用纯 HTTP 封装，不引入 GatewayServer、路由、中间件或新的服务外壳。现有 ipban 代码已经使用 gateway 类型，本轮不借此重组 namespace 或模块。

## 3. 最终调用关系

```text
客户端 socket
    ↓ Bronx recv / InBuf
HttpReqParser：Beast 请求 parser
    ├── 完整头部 → GwRequest → ReqCtx → 原中间件链
    └── 继续解析 body ← BodyReader 按需驱动
                              ↓ 解码后的 body 块
上游请求编码器：Beast serializer
    ↓ Bronx send
上游 socket
    ↓ Bronx recv / InBuf
HttpRespParser：Beast 响应 parser
    ├── 响应头 → 代理策略与下游响应对象
    └── body → 同一个响应 parser → BodyReader
                              ↓ 解码后的 body 块
下游响应编码器：Beast serializer
    ↓ Bronx send
客户端 socket
```

这里的“解码”移除 HTTP 分帧，不自动移除 `Content-Encoding: gzip`。网络读取块、HTTP chunk 和 BodyReader 返回块不要求一一对应。

### 3.1 协议包装与对象归属

- 在 `http_parse.h/.cpp` 保留 `HttpReqParser`、`HttpRespParser`，Beast 具体类型优先藏在实现文件中；必要时使用局部 Impl，避免模板类型扩散到业务头文件。
- 每条消息一个 parser；消息结束后新建下一条，不能把已经完成的 parser 直接继续用于下一条请求。
- `GatewayConnection` 与当前请求的 BodyReader 共享该请求 parser 的生命周期；上游响应 parser 同样保留到 body 完成。
- parser 不反向持有连接或 ReqCtx，避免循环引用；连接中的 InBuf、socket 和 BodyReader 不得逃逸到连接结束后继续使用。
- parser 上下文在头部解析前确定请求/响应方向、上限，以及响应对应的方法。HEAD 的 `skip(true)` 必须在第一次投喂前设置。
- 现有 `isFinished()` 保留“头部完成”的兼容语义；另加明确的消息完成查询，不能直接把它映射成 Beast `is_done()`。
- `BodyFraming` 继续作为代理策略的观察信息；不再据此重建另一套 body 解码器。

业务头部读取第一版保留当前“收齐完整头块再交给 parser”的组织方式，减少连接层变动；`findHeaderEnd()` 只负责定位原始头块和执行长度/严格策略检查。Beast 包装支持增量投喂，body 持续使用原 parser；不把“保留完整头块读取”写成“Beast 只能一次解析”。

各入口显式传限制，不能统一套用 parser 默认值：

| 入口 | 头部预算 | body 处理 |
| --- | --- | --- |
| 网关业务请求 | GatewayOptions::maxHeaderSize，当前默认 8 KiB | maxBodySize，当前默认 16 MiB |
| 普通上游响应 | 当前 64 KiB | 显式关闭默认总量限制，有限缓冲区流式转发 |
| WS 上游握手 | 64 KiB | 只解析完整 101 头，剩余字节交隧道 |
| 网关 admin | 明确 8 KiB，作为现有按读取次数停止方式的收紧 | 不为管理动作等待正文，响应后关闭连接 |
| Hub HTTP | 保持 4 KiB | 不启动业务正文读取，响应后关闭连接 |

一次 recv 同时读到头、body 或下一条消息时，头部长度只计算到头结束位置，不能拿整个 InBuf::readable() 判定头超限。内部 Beast 合计预算与入口头预算的分离见第 5.2 节。

### 3.2 纯内存解析契约

| 输入/结果 | 约束 |
| --- | --- |
| 输入 | 连续未消费字节；不传 socket、Stream 或回调式网络读取器 |
| 消费量 | 返回本次实际消费的原始字节数；即使同时报告错误，也按消费量处理缓冲区 |
| need_more | 尚需输入，不是报文错误；保留未消费尾部，补充后再投喂 |
| need_buffer | body 输出空间需要更新，不是网络错误 |
| 头部完成 | 可以进入业务；不会提前消费业务尚未决定读取的 body |
| 消息完成 | body 与终止分帧已完整验证，才允许判断复用或开始下一条消息 |
| 升级 | 完成 HTTP 握手后停止 HTTP 消费，剩余字节交给隧道 |
| EOF | 由外部驱动显式通知；只有协议允许以 EOF 定界时才算正常结束 |
| 硬错误 | 记录为协议错误，不尝试在同一 parser 上容错重同步下一条消息 |

默认头阶段使用非 eager 处理并在头完成处停下。不得用 `skip(true)` 来实现普通请求的“只读头”；skip 表达该消息没有要读取的 body，会使后续 BodyReader 无法继续。

### 3.3 BodyReader 驱动

继续支持 `readChunk(std::string& out)` 的现有约定：追加本次产出，返回本次字节数；0 仅表示消息正常完成，负数表示失败。

读取过程：

1. 提供有限大小的 body 输出缓冲区，先消费 InBuf 已有字节。
2. 通过同一 parser 产生解码后的 body，产出后及时返回业务，保持背压。
3. 只消费 chunk 长度行等元数据而未产出 body 时继续推进，不能错误地返回 0。
4. 确认需要更多输入后才从 Bronx socket 补读；等待仍由现有 hook/Fiber 处理。
5. 读取到 EOF 时区分未开始新消息、完整消息、until-close 消息和被截断的消息。

请求体限制在第一次解析头前传入 Beast，避免默认限制误伤。上游响应显式使用 `body_limit(boost::none)` 保持当前流式大响应行为，不默用 Beast 的 8 MiB 默认值；输入/输出块仍有界。现有正文读取后的错误查询、drain、fill observer、trace 与峰值统计继续有效。

删除原 `read_clen/readChunked/read_until_close` 中的协议状态机后，不为兼容旧测试保留第二条解码路径。只接收 BodyFraming 的旧 BodyReader 构造方式需要连同测试改成关联真实 parser 状态。

### 3.4 输出编码与现有发送接口

增加一个必要的有状态输出包装，建议短名 `HttpWriter`，放在 `include/http_write.h` 与 `http_write.cpp`；负责请求/响应头、CL/chunked/close-delimited body 和结束状态，内部使用 Beast serializer。

- 编码器只生成缓冲区、接受消费量，不调用 SendAll、Stream 或 hook。
- 完整响应、流式上游请求、流式下游响应分别持有自己的 writer，消息对象与 serializer 一起存活。
- `next()` 的 visitor 内不执行 I/O、不 yield。第一版把待发送片段复制到有界自有缓冲区，退出 visitor 后再发送，避免带出临时 buffer sequence 或悬空视图。
- 实际发送成功多少编码字节，就消费多少；不能用 body 字节数替代线上字节数。短写保留游标；SendAll 中途失败且不能返回精确游标时关闭该连接，不假装整段已发送。
- 一个 body 块对应的输出尚未消费完，不覆盖该块；先完成下游输出，再读取下一块，保持现有流式背压。
- body 结束必须显式通知，chunked 终止块只生成一次。空 body 块不能被误当作结束信号。
- CL 模式核对实际 body 总量，避免上层少给/多给数据仍报告发送成功。

当前下游代理与本地 SSE 共用 `sendStreamChunk()` 和 `finishStream()`，由连接内部的 BodyEncoder 选分帧，`sendBodyChunk()` 仍是原始线上字节的兼容入口。切换 Beast 时，以同一个 writer 贯通响应头、数据和结束，再替换上游请求方向的 encodeChunk/encodeEnd。上下游分别核对线上字节和唯一的结束帧。

`dumpHead()` 可以保留为只生成头部的兼容方法，但内部使用 Beast 的头部序列化；生产流式消息必须从头到尾使用同一 writer。不能 dump 完头后又建立完整 serializer，导致第二次发送消息头。纯头输出需要明确停在头部，不生成空 body 的终止块。

## 4. 已发现的易接错点与适配决定

| 编号 | 当前事实/冲突 | 适配与必须验证的结果 |
| --- | --- | --- |
| A01 | conn.cpp 局部 parser 头完成后销毁，BodyReader 另算边界 | 持有同一个 parser 到消息完成；覆盖头/body 同包、分片和连续请求 |
| A02 | 现有 isFinished 表示头完成 | 保留语义，新增消息完成查询；有 body 的头完成不得被当作整个消息结束 |
| A03 | execute 注释声称半包安全，现有实现按完整头块使用 | 重写准确契约；增量调用始终保留未消费尾部，不把上一批所有字节重复投喂 |
| A04 | 上游头后可能已有 body 或下一段临时响应 | 只 consume parser 返回的量，不 consume 整个 InBuf；每条临时响应使用独立 parser |
| A05 | 上游请求在转发循环编码，下游响应与本地 SSE 由连接流式入口编码 | writer 接收解码后的 body，覆盖重复分帧、遗漏结束帧和长度错误 |
| A06 | BodyReader 默认请求上限 16 MiB，而 Beast 默认请求/响应上限不同 | 显式传现有请求上限；上游响应按当前允许流式大响应的行为显式设置限制，第一版不套用默认 8 MiB |
| A07 | 原始头部同时保存在 map/list，重复 Set-Cookie 依赖 list | 从 Beast 按顺序逐项 addHeader，输出优先 HeaderList；避免 setHeader 覆盖重复字段 |
| A08 | XFF 特殊合并、Vary token 合并属于现有业务行为 | 保留各自规则；不同头不能统一逗号合并，尤其 Set-Cookie |
| A09 | Beast 不负责把 request-target 拆成现有 path/query | 做最小 target 适配，保留百分号编码；具体入口形式按第 5 节执行 |
| A10 | HEAD/1xx/204/304 无线上 body，HEAD 可声明非零 CL | 解析、编码均传方法/状态上下文；不能自动 prepare_payload 把 HEAD 长度改成 0 |
| A11 | upstream.cpp 会跳过最多 8 条临时响应，并自行处理 Expect | 保留数量预算与 100-continue 决策，发送完头不能因等待 body 而让双方互等 |
| A12 | 普通代理不接受上游 101，WS 分支另行校验握手 | 保留分支；101 后预读数据交双泵，绝不 HTTP drain 或入连接池 |
| A13 | conn_pool.cpp 只窥探内核 socket，无法看到用户缓冲区 | 归还前增加/保留 parser 完成、两端输出无错、ubuf 无残留等条件；MSG_PEEK 仅补充检查 |
| A14 | upstream.cpp 当前到 body 结束时未把所有下游写失败纳入 reusable 条件 | writer 的结束/发送状态进入归还条件，避免失败请求被标为完整成功；保留既有 UpRet 归属 |
| A15 | 默认 Beast 可接受部分旧式语法，且版本间有安全行为变化 | 固定版本，加第 5 节的严格入口策略；不为通过旧测试打开宽松兼容路径 |
| A16 | 网关 admin 用旧 wrapper，Hub HTTP 只匹配首行并手拼响应 | 两处均纳入替换；不因业务口切换就宣布所有产品 HTTP 已切换 |
| A17 | fuzz Makefile 和 CMake 显式依赖 gw_parser 生成文件 | 两条构建路径同步修改；独立 fuzz 只链接纯协议文件，不拉入 socket/hook |
| A18 | sendBodyChunk 保留原始字节语义，sendStreamChunk 接收解码后的 body | 核对旧调用点与测试，明确各入口的数据表示和生命周期 |
| A19 | keep-alive/drain、metrics 和响应提交状态分布在连接与 middleware | 消息/发送状态映射回 RespState、ReqCut、UpRet；不重复响应、重复计数或带错状态复用 |
| A20 | 现有 deadline、socket timeout 与注释中的“读完超时”不完全是同一概念 | 保留既有 per-I/O timeout 和上游 total deadline 的实际合同，不能把迁移写成已实现绝对头/body deadline |
| A21 | 1.92 的头和 trailer 字段解析共用剩余 header_limit，且解析后修改该值不符合 API 契约 | 开始前设合计内部预算；原始头块独立限制，trailer 独立计数，不能到头完成后重新设 header_limit |

## 5. 协议兼容与收紧策略

以下是本计划的行为决定。实施时为每项保留固定输入和预期，区分主动收紧与实现回归。

### 5.1 请求头与请求目标

- 保留合法未知方法原文，使用 Beast `method_string()` 映射，不把所有未知方法变成 INVALID 字面量。
- 只接受本轮支持的 HTTP/1.0、HTTP/1.1；其他线上版本继续明确拒绝，不因 Beast 的解析能力自动开放新协议。
- origin-form 保留 path/query 的原始编码，不做 URL 解码、路径归一化或重写顺序调整；路由仍读取 getPath/getQuery。
- `OPTIONS *` 单独处理。第一版不扩展正向代理：absolute-form 在反代入口明确拒绝 400；CONNECT/authority-form 不新增隧道，明确拒绝 501。把与旧实现的差异记录为入口收紧。
- request-target 出现原始 fragment 标记 `#` 时拒绝，不静默拆掉；`%23` 保持编码。
- HTTP/1.1 检查 Host 存在且唯一，拒绝冲突/重复 Host；HTTP/1.0 按其语义处理。
- 拒绝 obs-fold；在原始头块上检查行首折叠，避免 Beast 归一化后失去判断依据。此检查不另建 HTTP 语法或分帧状态机。
- CL/TE 同时出现拒绝；重复且冲突 CL 拒绝。数值完全一致的合法重复 CL 可接受，但发往上游时规范为一份 CL。
- 请求与响应的 Transfer-Encoding 第一版仅支持 chunked。`gzip, chunked` 等其他 transfer coding 不解码也不冒充已解码：请求拒绝，上游响应判为坏响应。
- 旧测试接受的 `Transfer-Encoding: chunked;foo=bar` 改为拒绝。它不是长度行上的 chunk extension；合法 chunk extension 仍由 Beast 解析。
- 重复 chunked、非法编码顺序、溢出长度、畸形 CRLF 等交 Beast 与严格策略一起拒绝，不写另一份宽松分帧逻辑。

Beast serializer 不是任意业务字符串的安全清洗器。对配置注入、认证透传等构造的字段和值，保留/补齐合法 token、控制字符和 CR/LF 检查，避免把不可信值直接放入线上请求头。

### 5.2 body、trailer、压缩

- 请求体上限沿用 GatewayOptions；CL 超限可在头阶段拒绝，chunked 在解析过程中累计并拒绝，不等待整个 body 缓冲。
- 保留旧 trailer 的“有界读取、丢弃、不透传”策略。Beast 验证 trailer 语法；不得把末尾字段回写到业务已使用的请求头。
- Beast 默认 parser 可能把部分允许的 trailer 合并进消息容器，适配层必须隔离。头完成时物化 GwRequest/GwResponse，此后不回填；必要时使用 basic_parser 的 trailer 回调实现验证与丢弃。
- trailer 不超过 32 个字段、每条原始字段行不超过 8 KiB，累计不超过 256 KiB 加结束空行；拒绝 trailer 的 obs-fold。按实际原始字节计数，不能用去掉空白后的字段长度冒充线上长度。
- 1.92 的 header_limit 同时约束后面的 trailer 字段，且文档禁止开始解析后修改。开始前把内部预算设为“入口头上限 + trailer 总预算”，同时由现有完整头块检查独立保证入口头上限；按 Beast 终块/trailer 状态与实际消费区间检查独立 trailer 预算。所有尺寸相加、转成 uint32_t 前检查溢出。
- 不得通过重设 header_limit、重置 parser 或另建手写 chunked 解码器绕过限制。默认 parser 的回调不满足隔离与计数要求时，在 http_parse.cpp 内使用 Beast 正式 basic_parser 回调接口适配；头、body、trailer 仍由一个 Beast 状态机处理。
- `Content-Encoding: gzip` 的内容保持压缩字节流与相应头部。Beast 去除 chunked 后仍是 gzip 数据；本轮不解压，不改 WAF 的现有 body 检查范围。
- 直到 socket EOF 的上游响应，仅在外部确认正常 EOF 后完成；CL/chunked 未结束遇到 EOF 为截断，不能合成成功终止块。

### 5.3 响应、连接与拒绝路径

- HEAD 不等待/转发 body，可保留合法的表示长度。1xx、204 不生成 body 和非法 CL/TE；304 按无 body 语义处理，可保留合法元数据，单列兼容测试。
- 普通空响应需要明确 `Content-Length: 0`，避免下游误等 EOF；禁止 CL/TE 同时发送。
- HTTP/1.0 下游不发送 chunked。长度未知时采用关闭定界并关闭连接；不能沿用当前按上游 framing 直接给所有客户端加 chunked 的组织方式。
- `Expect: 100-continue` 保留当前代理决策：合法且确有 body 时，在允许上传后发临时响应，再读 body；其他 Expect 保留 417。鉴权等提前拒绝不等待上传 body。
- 请求/响应 body 已部分发出后才发现错误，只能中止对应连接、记录错误；不能追加第二个完整错误响应或伪造正常结束块。
- 决定关闭、drain 或进入隧道时不再排空 HTTP body。只有准备 keep-alive 复用时才执行有界、受超时控制的 drain。
- 上游重试只保留原有无 body 且方法允许的条件。已经消费的流式 body 不可自动重放；重新连接重发时必须创建新的 serializer 状态。
- 入池必须消息完整、精确定界、上游允许复用、无用户态残留、无编码/发送/取消错误，且最终写出完成。关闭定界响应与隧道连接不入池。

### 5.4 WebSocket、admin、Hub HTTP

WS 保留 Sec-WebSocket-Accept、Connection/Upgrade 校验、子协议与扩展选择、超时、半关闭和资源回收。分别转交客户端请求头后的预读字节、上游 101 头后的预读字节，各只转发一次。只改 HTTP 握手编解码，不引入 Beast websocket::stream 或帧压缩能力。

网关 admin 继续一连接一个管理请求，复用完整头解析与 writer，明确头部字节上限，不借协议替换增加/放宽端点权限或改变 query 解码。Hub HTTP 保留 4 KiB 头上限、3 秒接收超时、64 连接限制和 healthz/metrics 的返回逻辑；先验证完整 HTTP 头，再执行动作，响应保持 Connection: close。

## 6. 错误、超时、调度与内存边界

| 结果 | 外部驱动如何处理 |
| --- | --- |
| 正常 need_more / need_buffer | 补输入/换输出缓冲区，不能直接回复 400 或空转 |
| 请求头格式/分帧错误 | 400，标记 BAD_HEADER，关闭连接 |
| 请求头超限 | 431，标记 HEADER_TOO_LARGE，关闭连接 |
| 请求体超限 | 未提交响应时 413；已经提交则中止，标记 BODY_TOO_LARGE |
| 请求体畸形/截断 | 未提交响应时 400；已经提交则中止，标记 BAD_BODY |
| 上游协议/分帧错误 | 未提交下游响应时 502；已提交则关闭，下游不补第二个响应 |
| 上游 deadline/接收超时 | 保留 504 和 TIMEOUT 口径，不误计为协议解析失败 |
| 取消、停机、下游发送失败 | 沿用既有终止/WRITE_FAIL 口径，连接不入池 |
| 分配/构造异常 | 在适配或连接边界转换为本地资源/编码错误；尚未提交且可以响应时返回 500，已提交则中止；清理连接和上游占用，不能统一误报为客户端 400 |

- 协议错误使用 error_code；便捷构造 API 可能抛异常，不能仅因 parser 使用 ec 就宣称整条路径 noexcept。
- 不让异常越过 Fiber 的栈入口。catch 中仅完成错误保存与清理，退出 catch 后再执行可能 yield 的日志/网络动作；不在析构中引入等待。
- 同一 parser/serializer 串行独占；两次调用之间允许 Fiber 迁移，不把对象绑死到 worker，不保存线程局部 errno 地址。
- I/O 错误按现有 hook/GetFiberErrno 约定立即采样，再执行解析或日志；HTTP 错误不借用 errno 表达。
- 协议层不创建线程、事件循环、定时器或信号处理器，也不自行 sleep/等待。输出 visitor 和自定义 body 回调同样遵守。
- 限制单次 body 输出与输入批量，维护进度检查：没有消费、没有产出且没有明确需要输入/输出的状态时视为驱动错误，不能自旋。
- 标准分配器与 new/malloc 符合当前框架。现有 GwPool、协程栈池均为显式同步分配体系，不借迁移改成协程分配或改全局分配器。
- 初版直接传连续 InBuf，避开 Beast 合并多个大缓冲区时的内部临时分配；本轮不追求零复制或零系统调用认证。

## 7. Boost 依赖与构建适配

当前项目在 config.h 已使用 `boost/lexical_cast.hpp`，顶层 CMake 尚未显式统一 Boost 版本。本机独立样例使用的系统 Boost 为 1.83，不能直接当作 1.92 接入验证。

实施顺序：

1. 准备完整、可离线使用的固定版本 Boost 1.92.0 头文件/安装前缀，保存来源、校验值和许可证；不把仅一份新版 Beast 头目录拼到旧系统 Boost 上。
2. 在顶层 CMake 显式查找固定版本，使用该前缀提供的 Boost::headers。依赖缺失/版本不符时配置失败，不悄悄回落 1.83，不在构建中自动下载另一个版本。
3. 将 Boost::headers 加入现有 bronx_core 的同一条无关键字 target_link_libraries 签名，或一致调整该 target 的所有调用；禁止把 PUBLIC/PRIVATE 签名直接混到当前无关键字签名中。
4. 确认 gw/hub/banctl、测试与 config.h 统一使用同一套 Boost 头文件。Beast 类型不扩散到业务 public API，不额外引入 Asio runtime 或 Boost.Context。
5. 不需要 Boost.Beast 的 socket/SSL stream 算法，也不因 HTTP 引入新的 libssl 版本或更换现有 JWT 的密码库。
6. 更新独立 fuzz Makefile 的 include 路径、版本检查和编译单元，沿用项目确定的 Boost 前缀；不能让主构建用 1.92、fuzz 悄悄用 1.83。
7. 所有产品入口与独立 fuzz 均切换后，删除旧 parser 的 CMake/Makefile 收集、源码 include、旧专用依赖和生成文件；保留必要来源/历史说明，不在产品构建中留双解析器回退。

直接构建树和正常/sanitizer 输出路径继续遵守根 AGENTS.md。依赖安装或构建不等于部署；不得覆盖正在运行的 Demo 副本或改动业务 YAML、数据库。

## 8. 分阶段实施清单

下表跟踪 Beast 迁移。SSE 已在当前明文路径落地，P2/P3 将同一条流式发送入口切到 Beast，P4 复跑集成。每个阶段保持可构建，切换完成后清理旧的协议实现。

| 阶段 | 工作 | 阶段退出条件 |
| --- | --- | --- |
| P0 | 固定 Boost 依赖，记录普通构建与已有定向回归基线；冻结第 5 节行为差异 | 版本、头文件来源、源码状态、命令和失败基线可追溯 |
| P1 | 在现有 http_parse 包装里接入请求/响应 Beast parser，贯通消息状态和限制 | 纯内存分片、消息边界、错误映射通过；旧头/body 分离问题已有落地接口 |
| P2 | BodyReader 改为驱动原 parser；连接和上游响应持有正确生命周期 | body 流式、截断、drain、HEAD、临时响应、连续消息通过；不保留手写解码分支 |
| P3 | 实现 HttpWriter，替换请求/响应头与双向 body 输出，贯通本地和代理 SSE | header/body/finish 共用一个 writer，覆盖短写、空响应、HTTP/1.0、重复头与背压 |
| P4 | 适配 WS 握手、网关 admin、Hub HTTP；核对连接池、重试、trace 和提交状态 | 所有产品 HTTP 入口已覆盖；预读字节不丢、不重放；错误连接不入池 |
| P5 | 更新独立 fuzz、CMake，去除旧 parser/BodyEncoder 协议实现及错误注释 | 全新构建不依赖 Ragel/Mongrel 文件；原 harness 假设已移除 |
| P6 | 普通 Debug/优化构建、聚焦 sanitizer 与隔离进程回归；更新当前开发说明 | 按第 9 节记录实际结果和未验证项，不使用历史压测作为证据 |

每阶段失败先定位并保留输入、日志与编译配置，不通过关闭断言、放宽解析策略或退回旧 parser 掩盖差异。回退按阶段提交恢复代码与构建依赖；运行数据、证书、日志和数据库不参与回退。

## 9. 验证与验收

本节是 Beast 迁移的实施验收。当前 SSE 的实际验证单列在第 12 节。

### 9.1 纯内存与真实连接用例

| 层面 | 必须覆盖 |
| --- | --- |
| 头解析 | 逐字节/随机切分、完整头+body 同包、8 KiB 边界、大小写、未知方法、Host、target/query 原文、主动收紧语法 |
| 消息状态 | 头完成但 body 未到、仅 chunk 元数据有进展、零字节输入、完成后新 parser、下一条消息残留完整保留 |
| 分帧 | CL 0/正常/冲突/溢出、CL+TE 两种顺序、合法 chunk extension、错误 CRLF、0 块、trailer 限制、EOF 截断 |
| 流式 | 小输出缓冲区、大于多个缓冲区的 body、SSE；不累计完整消息，消费者停止时不继续读入 body |
| 输出 | 部分消费、短写、中途失败、header-only、空 body、CL 计数、终止块恰好一次、HTTP/1.0 不出现 chunked |
| HTTP 语义 | HEAD/204/304、临时响应上限、Expect 成功与拒绝、提前鉴权拒绝、gzip 内容字节和头保持一致 |
| 代理安全 | 重复 Set-Cookie、Vary/XFF、Connection 指定逐跳头、配置头注入、坏上游响应映射与不入池 |
| WS | 合法/非法 101、Accept 校验、客户端/上游头后首帧预读、双向半关闭、停止回收，不改成帧终结器 |
| 生命周期 | 连续 keep-alive、未读 body drain、socket 取消、上游重连/允许重试、响应已提交后的失败；work stealing 下的定向集成 |
| 控制入口 | 网关 healthz/routes/stats/metrics/reload/trace 和 Hub healthz/metrics 的正常、畸形、超限与停止路径 |

优先扩展现有 `test_gw_parser`、`test_gw_body`、`test_gw_boundary`、`test_gw_connection`、`test_gw_proxy` 等 target，不为简单包装创建大量镜像测试。新增确有需要的测试按当前目录和 CMake 清单组织，断言在 NDEBUG 下仍有效。

### 9.2 实施后的命令入口

从仓库根执行，先准备固定版本 Boost 前缀。测试是直接执行文件，不使用 CTest：

```bash
cmake -S . -B build-bx-tests -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-tests --target \
  test_gw_parser test_gw_body test_gw_boundary test_gw_connection \
  test_gw_proxy test_gw_builtin test_gw_core test_gateway_v2 \
  test_gw_metrics test_gw_metrics_upstream test_gw_reload_offload \
  test_api_gw_process test_api_gw_chain test_api_gw_trace \
  test_api_gw_lifecycle test_api_gw_journey test_ipban_resync --parallel 4
./build-bx-tests/test/gateway/test_gw_parser
./build-bx-tests/test/gateway/test_gw_body
./build-bx-tests/test/gateway/test_gw_boundary
./build-bx-tests/test/gateway/test_gw_connection
./build-bx-tests/test/gateway/test_gw_proxy
./build-bx-tests/test/api_gw/test_api_gw_process
./build-bx-tests/test/api_gw/test_api_gw_chain
./build-bx-tests/test/api_gw/test_api_gw_trace
```

上面其余构建 target 也逐项直接运行，记录退出码与日志。另建优化构建重跑同一组关键测试，不能只用 Debug 通过代表发布构建通过。

```bash
cmake -S . -B build-bx-asan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=address,undefined
cmake --build build-bx-asan --target test_gw_parser test_gw_body test_gw_boundary test_gw_connection test_gw_proxy --parallel 4

cmake -S . -B build-bx-tsan -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=thread
cmake --build build-bx-tsan --target test_gw_connection test_gw_proxy --parallel 4
```

分别直接执行对应构建树的上述测试；记录编译器、sanitizer 诊断和适用性。不能因使用有栈协程整体跳过 sanitizer，也不借本轮展开无关内核修复。

独立 fuzz 在 Makefile 更新后执行 seed 回归，再做有时间预算的请求/响应、分片与 body/trailer fuzz。harness 使用与产品一致的消费量、输出缓冲区和 EOF 契约；旧“只找完整头块、不得增量调用”的限制不能原样照搬。原测试 seeds 保留并扩展，不用历史运行次数声称本轮通过。

进程测试继续用动态 loopback 端口、独立 `/tmp` 运行根、UDS、YAML 和 SQLite，deadline 等待与 RAII 清理。不得拿正式业务配置、数据库或 Demo 运行目录做测试夹具；不安排旧压测套件。

### 9.3 最终检查清单

- [x] 固定 Boost 版本；普通构建、sanitizer、fuzz 使用同一套依赖。
- [x] 所有产品 HTTP 入口和两个代理方向已替换，旧 gw_parser 无编译或运行依赖。
- [x] 头部完整交业务，body 流式且与头共享解析状态；gzip 保持内容编码语义。
- [x] 头完成、消息完成、升级、EOF、错误状态清楚，未消费字节不丢失。
- [x] 输出只编码一次，明确 finish；HEAD/1xx/204/304、HTTP/1.0、Expect、WS 已定向验证。
- [x] 错误响应、RespState、ReqCut、UpRet 与入池条件一致，没有重复响应/计数。
- [x] Bronx 调度、hook、上下文切换和内存分配体系保持原有实现；协议调用内部不 I/O/yield。
- [x] 第 11 节风格检查通过，未引入无关重命名、格式化或目录重组。
- [x] 第 13 节列出改动、实测结果、依赖版本和部署验证边界。

## 10. TLS、连接复用和性能

- 明文先沿现有连接 Fiber 验证 HTTP 接口。TLS 的通用引擎和 Stream 可以并行开发。接入时，入站 `GatewayServer::onConnection` 握手成功后才创建 HTTP 连接。代理请求、响应、错误、`100 Continue` 和 Upgrade 统一沿现有 Stream 写路径交付明文。原始 socket 保留地址、连接跟踪和取消职责。[TLS 子系统详细设计](<Bronx TLS 子系统详细设计（2026-12-01）.md>)
- HTTPS endpoint 的 ALPN 支持 `http/1.1`。对端无 ALPN 时依 TLS 配置进入 HTTP/1.1。TLS 连接固定自己的配置代次，请求取得当时的业务快照。上游连接池保存完整 Stream，并以验证身份和配置代次隔离。HTTP 归还前确认完整消费和写出、无预读残留和失败。TLS 路径还须确认应用明文和待写密文的状态，处理会话票据等控制记录。升级时连同两侧 Stream 和各自的预读明文移交现有隧道。[TLS 子系统升级计划](<Bronx TLS 子系统升级计划（2026-12-01）.md>)
- HTTP 只接受传输层报告的正常 EOF。TLS 正常关闭由 `close_notify` 确认，裸 TCP FIN 按传输截断处理。握手、普通写入和关闭使用 TLS 定义的操作期限。HTTP 保留建流截止与长流空闲的区分，连接驱动负责实际等待及取消。SSE 在 TLS 接入时由 Stream 的关闭与错误通知唤醒，驱动仍负责 SSL 状态。
- 热路径先消耗现有连续 `InBuf`，同一连接复用已有容量。移动消费游标，必要时才压缩或扩容。常规头阶段使用增量解析和已扫描位置，严格策略需要的原始头数据独立有界，避免每次分片都扫描或复制完整头。保留第 3.1 节的完整头块适配作为初次接入步骤，等价测试通过后再去掉重复扫描和复制。
- 流式数据按有限块传递。只有下游已消费当前块才继续上游读入。Beast visitor 的缓冲区生命周期确认之前使用有界自有暂存，优先复用已有容量。保留小响应合并写的机会。普通代理单 Fiber 驱动，流和传输状态随连接或租约保活，worker 本地资源用于可丢弃的优化。
- 记录优化构建的对照数据。最少覆盖短响应 keep-alive、长 body 和 SSE 慢下游，观察请求吞吐、CPU、首段延迟、每连接峰值缓冲、每请求分配和读写次数。落实内存界限和背压，再根据数据决定是否引入自定义 allocator、scatter/gather 或分片池。

## 11. 代码风格与组织要求（必须遵守）

实现前先对照当前 `http_parse.cpp`、`body.cpp`、`conn.cpp`、`http_msg.cpp`、`upstream.cpp` 和邻近头文件。旧计划中的类名、文件名及其他框架示例不能替代当前项目风格。

| 项目 | 约束 |
| --- | --- |
| 语言/namespace | 使用 C++20，沿用 bronx、bronx::gateway、bronx::ipban，不创建第二套项目根 namespace |
| 文件 | 保持 src/gateway/*.cpp 与 include/*.h 的现有位置；必要新增使用短名 http_write.h/.cpp，不建立 CodecEngine/TransportAdapter 等平行目录树 |
| 类型 | 延用 HttpReqParser、HttpRespParser、GwRequest、GwResponse、BodyReader、GatewayConnection、ReqCtx；新增类型短且职责单一，不为套库批量改名 |
| 函数 | 贴近所在文件的现有命名，如 execute/readChunk/sendResponse、局部 read_up_head/build_req_head；不强制全仓统一大小写风格，不把旧 helper 顺手重命名 |
| 变量/成员 | 局部用 parser、buf、req、rsp、used 等短名；gateway 新成员沿用 m_ 前缀，options 结构沿用现有字段风格；不把 core 的成员风格带来替换 gateway |
| 实现结构 | 保留早返回、现有错误枚举和 RAII 组织；私有 helper 放邻近 .cpp，不建立通用插件/后端注册框架；公共接口只暴露业务真正需要的状态 |
| Beast 类型 | 优先限制在协议实现文件；不能把所有 middleware 改成 Beast message 或引入 Asio socket/executor 依赖 |
| 注释/格式 | 使用短注释解释协议边界、所有权与非直观分支；修正过时注释，不写大段重复代码的说明；按文件附近缩进、括号和 include 方式写，不全仓格式化 |
| 测试 | 延用现有 helper、断言、命名和目录，不另引入测试框架；仅对协议差异和真实边界加覆盖 |

代码审查必须检查 diff 是否含无关命名、函数拆分、目录搬迁、include 整理或内核改造。风格不一致不能以“第三方示例就是这样”作为理由。

## 12. SSE

SSE 透明代理沿当前按块读取和写出的 HTTP 路径，识别带 body 的 `200` 响应及去掉参数后的完整媒体类型 `text/event-stream`。网关保留 Last-Event-ID、内容编码和缓存头的端到端语义。事件和 UTF-8 字符允许跨传输块。代理逐块透传，心跳、重连和按 ID 重放由对应端负责。HTTP/1.0 的未知长度响应走关闭定界。[代理实现](src/gateway/upstream.cpp)

| 能力 | 明文实现与合同 |
| --- | --- |
| 建流与期限 | 上游建连、请求转发和响应头保留现有建流流程。识别 SSE 后，路由的 `sse.read_idle_ms` 可覆盖上游读空闲预算，`sse.write_ms` 可设置每次有界写的预算，两项为 0 时继承现有行为。`sse.max_ms` 为额外流寿命，默认 0。`sse.no_buffer: true` 补 `X-Accel-Buffering: no`，默认保留上游头。 |
| 本地发送 | handler 调用 `sendSse`，生产者仅持 `SseQueue`。事件支持 UTF-8、data 多行、event、id 和 retry。空 data 与缺失 data、空 id 与缺失 id 分开。队列默认单事件 64 KiB，排队 256 KiB，最多 256 项，可由构造参数调整字节预算。满时返回 FULL 或按期限等待。默认 15 秒心跳，0 关闭，发送和 finish 由同一 Fiber 推进。 |
| 取消与关闭 | 明文通过 reactor 新增的挂断事件槽监听完整挂断和错误。合法 TCP 写半关闭、排队的后续请求字节保留。RST、停机、寿命到期唤醒上游读取或本地发送队列。提交后的失败结束连接，正常完成才写 HTTP 终止帧。 |
| 观测 | 上游首部打点与 `UpRet` 继续独立记账。SSE 记录建流数、活跃、首部与首段 body 耗时、持续时间和固定分类的结束原因。首段 body 可能是事件的一部分。长流占用连接及上游并发租约，重载后自然收尾。 |

本地响应默认输出 `text/event-stream; charset=utf-8`、`Cache-Control: no-cache, no-transform`、`X-Accel-Buffering: no`。SSE 编码器生成事件文本，HTTP writer 负责分帧。业务 producer 决定事件内容和结束信号。TLS 接入后走同一明文 Stream。[SSE 接口](src/gateway/include/sse.h) · [SSE 实现](src/gateway/sse.cpp)

明文回归验证本地编码、队列、心跳、分片首段交付、慢端写超时、半关闭、RST、读空闲、寿命到期及停机时释放上游。[定向回归](test/gateway/test_gw_sse.cpp)

2026-12-01 的 Debug 构建直接运行 `test_gw_sse`（88 项）、`test_gw_proxy`、`test_gw_body`、`test_gw_boundary`、`test_gw_metrics`、`test_gw_reload_offload`、`test_iomanager_cancel` 与隔离真实进程 `test_api_gw_chain`（58 项），全部通过。独立 ASan/UBSan 构建运行 `test_gw_sse`、`test_gw_body` 和 `test_iomanager_cancel`，全部通过。

Beast 迁移后复跑了同一组 SSE 断言。入站、上游和双端 HTTPS 的长流取消、重载快照、慢端背压，以及外层代理和浏览器行为属于部署与 TLS 集成验证。

## 13. 证据边界与参考

### 13.1 实施结果

| 阶段 | 实际结果 |
| --- | --- |
| P0 | 锁定完整 Boost 1.92.0 发布包。CMake 和独立 fuzz 共用同一前缀，指定系统 Boost 1.83 时配置失败。核对到 1.93 beta 有更严格的 Transfer-Encoding 解析，当前适配器仅接受单一 `chunked`。迁移前 8 个定向测试通过。 |
| P1–P2 | 请求和响应分别持有同一 Beast parser 到消息完成。Beast 驱动正文分帧，适配器按原始字节执行头部和 trailer 预算。BodyReader 继续使用现有 InBuf 和 Bronx socket。 |
| P3 | HttpWriter 负责完整响应和上下游的流式头、正文与结束。小响应仍可把头与正文合并发送。本地与代理 SSE 使用同一发送入口。 |
| P4 | WebSocket 的 HTTP 握手、网关 admin、Hub HTTP 与 HTTP 探活均切换。代理重试建立新 writer，连接归还同时检查解析完成、最终写出和用户态残留。 |
| P5 | 旧 Ragel/Mongrel 生成文件与手写正文分帧已移出产品构建。独立 fuzz 覆盖请求与响应的增量投喂、正文和 EOF，保留历史 seeds。 |
| P6 | 验证结果见下节。 |

来源、SHA-256 与安装命令见[开发说明](docs/current/DEVELOPMENT.md)。编解码实现见 [http_parse.cpp](src/gateway/http_parse.cpp)、[http_write.cpp](src/gateway/http_write.cpp)。

### 13.2 验证结果

2026-12-01 在 Ubuntu AArch64、GCC 13.3.0 上执行。构建指定 `-DBRONX_BUILD_TESTS=ON`，按第 9 节直接运行二进制。

| 构建或工具 | 实际结果 |
| --- | --- |
| 迁移前 Debug | `test_gw_parser`、`test_gw_body`、`test_gw_boundary`、`test_gw_connection`、`test_gw_proxy`、`test_gw_sse`、`test_api_gw_chain`、`test_ipban_resync` 均通过。 |
| `build-bx-beast` Debug | 第 9.2 节列出的目标，加 `test_gw_sse` 和 `test_api_gw_stress`，共 19 个通过。 |
| `build-bx-beast-release` Release | 同一组 19 个目标通过。首轮代理用例和 TSan 用例端口冲突，两个版本串行执行后通过。 |
| `build-bx-beast-asan` | ASan/UBSan 已运行 parser、body、boundary、connection、proxy、SSE 共 6 个目标，均通过。 |
| `build-bx-beast-tsan` | GCC TSan 在进入测试前报 `unexpected memory mapping`。最小空程序同样报错。 |
| `build-bx-beast-tsan-clang` | 用 Clang 18 单独配置和构建。连接 54 项、代理 243 项通过。 |
| 独立 fuzz | Clang 18、ASan/UBSan 执行 16 个 seeds。最终版本以 64 KiB 输入上限运行 400,319 次，进程正常退出。 |

进程测试使用独立运行根、临时数据库和动态端口。提交范围为明文 HTTP。TLS 接入、Demo 与部署验证由对应的运行阶段负责。

### 13.3 首版迁移对照（Release）

使用隔离真实 `gw` 进程、2 个 I/O worker 和同机 loopback 上游。短响应在 4 条持久连接上发出 2,000 次请求。长正文传输 12 MiB 定长响应。慢 SSE 读取 8 MiB 事件流，每次读 8 KiB 后暂停 0.6 ms。CPU 取网关进程的用户态和内核态时间。分配取 `malloc`、`calloc`、`realloc` 调用数。另用 `strace` 采样 socket 收发次数，短响应采样为 80 次请求。

| 场景 | 总耗时，旧版 → Beast | 首段延迟，旧版 → Beast | 网关 CPU，旧版 → Beast | 分配调用，旧版 → Beast | Socket 发送/接收，旧版 → Beast |
| --- | --- | --- | --- | --- | --- |
| 短响应 | 0.392 → 0.384 s（5,098 → 5,215 请求/s） | 0.634 → 0.633 ms（中位数） | 0.21 → 0.20 s | 136.4 → 154.7 次/请求 | 240/320 → 240/361 |
| 12 MiB 正文 | 0.0103 → 0.0116 s | 1.537 → 0.433 ms | 0.01 → 0.02 s | 152 → 161 | 3144/3145 → 3079/3080 |
| 8 MiB 慢 SSE | 1.029 → 1.000 s | 0.773 → 0.933 ms | 0.01 → 0.01 s | 4280 → 4407 | 4154/2109 → 4162/2109 |

采样到的网关进程 RSS 峰值为约 10.76 → 10.94 MiB。另在临时优化构建的 `InBuf::fill` 中采样，同样负载下单个读缓冲区的峰值容量为 4 → 8 KiB，峰值可读数据为 4,096 → 4,098 B。Beast 保留未消费的分帧尾部后继续读入，读缓冲因容量按倍数增长扩至 8 KiB。每个 writer 持有两个 4 KiB 缓冲区，BodyReader 每次产出最多 4 KiB。短响应分配调用增加约 13%。时间数据来自单轮同机对照。

### 13.4 缓冲和分配优化

发送路径借用调用方持有的正文，同步推进当前块的写出。发送驱动在协程栈上提供 4 KiB 的序列化暂存区。Beast visitor 只复制编码结果，返回后才交给 socket。每个 writer 使用 1 KiB 的内联区域存放头字段，较大的头部继续使用标准堆。上游请求发送完成后释放 writer，重试时重新构造。读缓冲压紧后如仍有至少 2 KiB 的空间，就先在现有容量内补读。[序列化实现](src/gateway/http_write.cpp) · [发送驱动](src/gateway/include/io.h) · [读缓冲](src/gateway/buf.cpp)

在相同的隔离明文场景下，使用 Release 构建交替跑了三轮前后对照，另外各抓取一轮 2,000 次短响应的分配栈。

| 指标 | 优化前 | 优化后 |
| --- | --- | --- |
| 短响应平均分配调用 | 151.1 次/请求 | 133.3 次/请求 |
| 短响应平均累计堆申请量 | 28.3 KiB/请求 | 13.1 KiB/请求 |
| 单个 writer 的堆申请量 | 8,760 B | 1,664 B |
| 单个读缓冲峰值容量 | 8 KiB | 4 KiB |

12 MiB 定长正文和 8 MiB 慢速 SSE 均完整转发，64 KiB 协程栈下复跑同样场景通过。六次短响应采样各发 2,000 次请求，总耗时中位数为 0.470 → 0.435 s。慢速 SSE 的总耗时中位数为 0.906 → 0.873 s，首段延迟样本波动明显。

Release 的 parser、body、boundary、connection、proxy、SSE、进程 chain 和 trace 共八项通过。ASan/UBSan 的 body、connection、proxy、SSE 共四项通过，Clang 18 TSan 的 connection、proxy 共两项通过。独立 fuzz 的 16 个 seeds 通过。

### 13.5 参考

- [Beast 1.92 源码](https://github.com/boostorg/beast/tree/boost-1.92.0)
- [缓冲区解析](https://www.boost.org/doc/libs/1_92_0/libs/beast/doc/html/beast/using_http/buffer_oriented_parsing.html)
- [缓冲区序列化](https://www.boost.org/doc/libs/1_92_0/libs/beast/doc/html/beast/using_http/buffer_oriented_serializing.html)
- [发布记录](https://www.boost.org/doc/libs/1_92_0/libs/beast/doc/html/beast/release_notes.html)
- [当前开发资料](docs/current/README.md)、[开发测试入口](docs/current/TESTING.md)

后续代码变化时，先更新本计划的状态与决策，再记录执行结果；不要把未来步骤直接改写为已完成事实。
