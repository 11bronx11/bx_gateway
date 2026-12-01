# 接手地图

核查日期：2026-11-27。以下是源码结构与调用关系，未据此声明当前测试通过或服务可用。

## 项目组成

Bronx 的底层负责协程调度、I/O 和应用生命周期；Gateway 在其上处理 HTTP 请求；Hub 独立管理动态 IP 规则，Gateway 通过本地快照判断是否放行。

| 位置 | 责任与阅读入口 |
| --- | --- |
| [api_gw/](../../api_gw/) | `gw.cpp`、`hub.cpp`、`banctl.cpp` 三个进程入口；`anchor.h` 定位运行根 |
| [src/bronx/core/](../../src/bronx/core/) | `ctx`、`fiber`、`exec`、`reactor`、hook、timer、CPU pool、offload、协程同步和任务队列 |
| [src/bronx/env/](../../src/bronx/env/) | 配置、日志、线程、锁和工具 |
| [src/bronx/net/](../../src/bronx/net/) | 地址、socket、stream、TCP listener |
| [src/bronx/misc/](../../src/bronx/misc/) | `BxApplication`、信号/重载/停机和 crash handler |
| [src/gateway/](../../src/gateway/) | 连接、HTTP 解析、中间件、路由、鉴权、转发、上游治理和 admin |
| [src/ipban/](../../src/ipban/) | 规则、举报、daemon、同步、Guard、SQLite 和 Hub HTTP admin |
| [tools/](../../tools/) | 内存池等共享实现，链接进 `bronx_core` |
| [test/](../../test/) | 按框架、网关、IP-ban 和真实进程划分的测试 |
| [demo/](../../demo/) | 独立运行根和观测组件，操作见 [Demo 手册](DEMO.md) |

## 一次网关请求

1. [gw.cpp](../../api_gw/gw.cpp) 创建应用、业务 I/O manager 和 admin I/O manager，加载业务快照并安装请求 handler。
2. [gateway.cpp](../../src/gateway/gateway.cpp) 接收连接，[conn.cpp](../../src/gateway/conn.cpp) 管理 HTTP 请求、body 与 keep-alive；请求头收齐后交给 parser。
3. handler 为当前请求取得配置快照；[conf.cpp](../../src/gateway/conf.cpp) 负责构建该快照及中间件顺序。
4. 请求经过 request-id、客户端地址、访问日志、安全头和 CORS 准备，再经过 IP 策略、健康检查、预检、维护和可选 WAF；命中拒绝条件就返回。
5. 路由、路由鉴权、路由限流通过后，进入 WebSocket 隧道或普通 HTTP proxy。
6. [upstream.cpp](../../src/gateway/upstream.cpp) 与上游组、连接池和熔断器配合，完成请求发送及响应流式回写；中间件回程记录结果。

改中间件时先看 `conf.cpp` 的装配顺序，再看 `include/middlewares/` 中的局部实现。实际启用能力取决于 YAML 和快照构建结果。

## 一条动态封禁规则

WAF/限流产生风险 → `Reporter` 经 submit UDS 举报 → Hub 的 `Daemon/Engine` 决策与按策略持久化 → `Session/Broadcaster` 经 subscribe UDS 推送 → 网关 `SyncClient` 校验 epoch/version → `Guard` 发布名单快照 → ban middleware 在后续请求查询。

人工操作由 `banctl` 经过独立 admin UDS 进入 Hub。协议与同步重点看 [proto.cpp](../../src/ipban/proto.cpp)、[session.cpp](../../src/ipban/session.cpp)、[pull.cpp](../../src/ipban/pull.cpp) 和 [guard.cpp](../../src/ipban/guard.cpp)。不要把控制面重连与业务请求的本地名单查询混为同一条调用链。

## 旧文档最容易误导的地方

- 当前使用 `BxCtx` 和 AArch64/x86_64 的 fcontext 风格汇编，见 [ctx.h](../../src/bronx/core/include/ctx.h) 与 [构建选择](../../src/bronx/CMakeLists.txt)。
- 每个 Fiber 使用独立栈；`fiber.stack_size` 默认最大可用范围为 1 MiB，实际值受配置影响。旧共享栈方案属于历史设想。
- 调度器统一使用 work stealing。多 worker 下，外部投递进入注入队列，worker 内的非绑定任务进入本地队列，空闲 worker 可以窃取。单 worker 按 FIFO 调度。旧 YAML 中的 `scheduler.mode` 按未知配置键忽略。[exec.cpp](../../src/bronx/core/src/exec.cpp)
- 历史 `example/`、`src/http/`、`src/chatroom/`、`bin/conf/` 和旧类名/文件名不能作为当前入口。
- 旧压测、对比排名、覆盖数量和 sanitizer 结果只属于各自历史执行记录。

## 继续开发

先按[开发说明](DEVELOPMENT.md)建立新构建目录，再按[测试入口](TESTING.md)为将要修改的模块建立本次结果。记录构建类型、命令和失败日志，后续跨架构、sanitizer 或部署验证按实际改动决定。

本轮没有更改 C++、CMake、运行 YAML、数据库或 Demo 状态，也没有运行产品或测试。文档搬迁仅同步了覆盖统计脚本的一处文档读取路径。
