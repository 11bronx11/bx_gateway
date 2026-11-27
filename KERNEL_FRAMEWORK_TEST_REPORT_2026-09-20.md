# 内核框架执行记录 2026-09-20

状态：本轮构建、功能、重复与双模式 10 分钟压力执行结束；不代表原计划完整验收通过。以本文件和 `build-kernel-*/kernel-validation/*/results.json` 为本轮证据；原计划和覆盖附件继续作为要求，不能把 executable 通过数当成 207 项义务的通过数。

## 范围与环境

- Linux AArch64，4 个可用 CPU，约 5.2 GiB 内存；GCC 13.3、Clang 18.1.3、CMake 3.28.3、Node 22.23.0。
- HEAD `7f120543f9828cf0fbe8fe2e219a92661a2d3e85`，大量已有未提交修改。runner 对实际 `src/`、`test/` 和 CMake 输入计算 SHA-256，记录在每轮 JSON，不能仅用 HEAD 标识源码。
- Debug、RelWithDebInfo `-O2 -g1 -DNDEBUG`、Clang ASan/UBSan 和 Clang TSan `-O1 -g1 -DNDEBUG`。目标串行构建 `--parallel 1`；直接运行 build 树测试，未使用 CTest。
- 不运行 gateway/IP-ban/API gateway、Demo、产品进程；构建核心归档会编译其中链接进来的业务 translation units，不能据此声称业务覆盖。
- 本轮没有部署或更新正在运行的服务，也没有重建 `bin/gw`、`bin/hub`、`bin/banctl`。
- 用户已撤回“最后 5 个审阅点”的限制；日志、配置等现有功能测试纳入执行。

## 本轮改动

产品修复：

1. `BxSocket::getLocalAddress()` 在 socket 关闭后返回 UnknownAddress，避免返回已退役 fd 的缓存地址。保留远端地址供 reconnect 使用；不在 close 路径增加地址 shared_ptr 写入。
2. `recv/recvfrom/recvmsg/send/sendto/sendmsg` 的 `MSG_DONTWAIT` 请求直通一次原调用，并发布 Fiber errno。此前会误入 EAGAIN 等待，最终变成超时。

测试和设施：

- 新增 `check_kernel.mjs`：功能清单、重复阶段、压力阶段、逐次日志/退出码/SAN 判定、源码哈希。负向探针检查明确退出码、诊断类型及源码文件。
- 新增 `test_kernel_contracts`：fd 并发首次登记/高 fd/取消代次、timer refresh/cancel/弱条件、跨线程栈回收、配置重入监听、六个带 flags 收发接口的非阻塞行为。
- 新增 `test_core_integration`：4 I/O worker、2 CPU worker、动态 loopback TCP、分片 ByteArray 帧、bounded TaskQueue、offload 成功/预期异常、FiberMutex/Condition、timer、配置读写和异步日志。按客户端序列检查每帧唯一性/校验值，末尾核对队列、CPU、事件、FD、线程和 Fiber。
- 增加 UBSan 真实溢出探针；栈池增加 `safe` 入口，使非 death/RLIMIT 路径可在 SAN 下运行并正常退出。
- 修正旧测试固定端口/固定 CPU 0 假设、运行 YAML 依赖及部分固定日志路径；socket/echo 实际读取双模式选择。

## 首次失败

首次日志一律保留，不以之后通过覆盖。

| 场景 | 分类 | 原因与处理 |
|---|---|---|
| Debug test_socket/close | 产品回归 | close 后缓存本地地址仍被返回；增加关闭状态检查 |
| Debug test_singleton | 本轮测试设施错误 | fork 子进程正常退出时删除父进程临时目录；清理限定为创建目录的 PID |
| Debug test_kernel_contracts/nonblocking-message | 产品契约错误 | MSG_DONTWAIT 误入协程等待；六个带 flags 接口修复并逐一回归 |
| Debug repeat integration/steal round 10 | 本轮集成测试错误 | stop 取消空闲 recv 被一概判失败；限定停止阶段接受 ECANCELED，修正后 Debug repeat 560/560 |
| Rel repeat integration/steal round 6 | 收尾观测失败，测试修正后通过 | 请求/队列/CPU 已排空，立即读 `/proc/self/task` 未达到基线；新增计数诊断与 100 ms 退出收敛上限，仍要求精确回到基线。后续 560/560 通过；首次失败没有具体线程数，不能把延迟退役解释视为已证实根因 |
| TSan test_socket 双模式 | 旧测试数据竞争 | 普通整型 g_checks/g_failed 被并发修改；改为 atomic，双模式复跑通过 |
| TSan test_socket_smoke 双模式 | 旧测试数据竞争 | 跨线程读写普通 bool bound；改为管理线程 bind/start，双模式复跑通过 |
| TSan test_log_layer | 旧测试起跑同步在 runtime 内无进展 | 90 秒超时；GDB 栈证明 16 个线程停在 start.load，主线程停在 TSan atomic store；改用 barrier 后保留原 16 线程和 80000 次 format，3.689 秒通过 |
| TSan repeat test_fiber_migration 第 1 轮 | 并行诊断期间超时，隔离后通过 | 与上述全核忙轮询诊断同时运行时触及子进程 deadline；解除忙轮询后隔离重复 182/182 通过，不将本次失败计成通过 |
| TSan repeat test_offload_migration/shared 第 5 轮 exception 子用例 | 尚未解释的偶发超时 | 子进程 10 秒 deadline；单独执行 exception 30 次通过，之后整套隔离重复 182/182 通过。缺少失败时线程栈，仍保留风险，不能因复跑通过撤销首次失败 |

| Profile | 功能矩阵最终证据 | 关键重复最终证据 |
|---|---|---|
| Debug | 74/74 | 560/560 |
| RelWithDebInfo | 74/74 | 560/560 |
| ASan/UBSan | 77/77，含 4 个预期负向探针 | 182/182 |
| TSan | 初跑 69/74；5 个失败格子修正后全部复跑通过 | 隔离执行 182/182 |

普通重复是 9 个关键目标 × 双模式 × 30 轮，加混合链路双模式各 10 轮；SAN 重复是同 9 个目标 × 双模式 × 10 轮，加混合链路双模式各一次。仅统计这些实际进程，不把轮数套用给所有目标。

后续修改的 socket、ByteArray、日志测试均已在四种适用 profile 回归；Debug 混合链路也在最后测试源码下补跑双模式。表内数字按当前矩阵去重；首次错误矩阵、诊断性运行和额外回归均另留日志，不算首次全绿。TSan 的偶发 offload 超时尚未解释，整个计划也尚未完整验收。

## 最终压力

单个持续工作的混合进程，每模式输入 270 秒，停止/排空并保持到 300 秒；4 个 I/O worker、2 个 CPU worker、8 个 TaskQueue consumer、队列容量 64、CPU 队列容量 64、固定校验 seed `0x5eeda19f`。常态 32 客户端，120 至 210 秒提升到 128，之后恢复 32；每连接每 32 个请求轮换连接。

| 模式 | 进程墙钟 | 响应数 | 接纳任务 | 明确拒绝 | 预期 CPU 异常 | RSS 采样范围 |
|---|---|---|---|---|---|---|
| SharedFifo | 300.032 秒 | 2,250,146 | 2,249,890 | 256 | 23,189 | 6,944 至 8,676 KiB |
| WorkStealing | 300.045 秒 | 2,251,926 | 2,251,777 | 149 | 23,214 | 6,988 至 8,636 KiB |

每模式 270 个运行采样，包含吞吐、p50/p95/p99、RSS/PSS、FD、线程、Fiber、pending event、队列积压和栈映射/回收/复用。通过条件包含逐帧序号和校验、接纳/完成/拒绝平衡、CPU/事件排空、日志行数精确落盘，以及 FD/线程/Fiber 回到存活设施基线。压力结果不替代下节列明的覆盖缺口，也不构成性能优劣比较。

压力 2/2 通过；两进程均 exit 0，无 signal。证据目录为 `build-kernel-rel/kernel-validation/stress-2026-09-20T03-42-19.887Z/`，该轮源码输入 SHA-256 为 `8a43f74461aa4c013fae4567dc9033a57ac1329197700a1be3ef29791a0d9348`。表内墙钟取 JSON 中的子进程计时；控制台打印还包含少量写日志时间。

## 命令

```bash
node test/bronx/check_kernel.mjs build-kernel-debug full
node test/bronx/check_kernel.mjs build-kernel-debug repeat
node test/bronx/check_kernel.mjs build-kernel-rel full
node test/bronx/check_kernel.mjs build-kernel-rel repeat
node test/bronx/check_kernel.mjs build-kernel-asan full
node test/bronx/check_kernel.mjs build-kernel-asan repeat
node test/bronx/check_kernel.mjs build-kernel-tsan full
node test/bronx/check_kernel.mjs build-kernel-tsan repeat
node test/bronx/check_kernel.mjs build-kernel-rel stress
```

这些是本轮入口；最终结果另行填写，不能从本节推断已经执行完成。

## 覆盖边界

- raw context 只在普通构建运行。SAN 的受管 Fiber、正常退出泄漏检查和负向检测能力分开判定。
- 原有生命周期子用例使用 `_exit()`，其通过不证明子进程 LSan 已执行；新混合链路和 sanitizer 正向程序正常退出。
- `test_scheduler_stealing` 内部本来就运行多种模式；外部重复计数不能再次乘成独立模式覆盖。
- R-01 至 R-14：现有受控测试覆盖 early wake、condition 通知、mutex cancel/handoff、取消后重获锁迁移、join 等待任务、offload 晚完成和 close hook 等场景。尚未逐一补齐所有指定窗口及每方向 100 次计数，不能宣布 14/14 完整通过。
- I-01 至 I-12：新混合链路不等于全部应用链路。部分初始化失败、独立 accept manager、所有信号/reload 交错及同进程完整应用实例反复销毁等仍须逐项核验。
- 最终压力实现 32/128 并发档、270 秒输入和 30 秒停止窗口；不包含计划全部 P-01 至 P-08 成分。尚缺完整 worker/writer 独立进度、socketpair 并发压力、timer 全操作、CPU 饱和、主动取消、完整 logger reload 和独立组件周期重建。必须如实报告已跑的具体负载。
- 原覆盖表的“补充”项目仍有未实现内容，例如 Hook 每接口全部短读写/EINTR/失败注入、timer 时间源回拨、所有分配/epoll/accept 失败回滚。已有模块测试通过不能抹去这些缺口。

机器可读账本为 [KERNEL_FRAMEWORK_COVERAGE_RESULTS_2026-09-20.json](KERNEL_FRAMEWORK_COVERAGE_RESULTS_2026-09-20.json)，含全部 241 个编号、候选目标和逐进程证据索引。它采用保守验收：仅 8 个已逐项核对完整断言和 profile 的编号标为通过，其他编号仍为待补充/待逐项验收。这不表示其他测试没有通过，而是拒绝用可执行文件的通过代替计划义务验收。

## 磁盘与收尾

开始时磁盘可用约 414 MiB。按用户授权，在确认没有构建/测试进程占用后，删除以下旧目录内的 `.o`、`.a` 和可执行文件，共 787 个文件、2,038,597,520 字节（约 1.90 GiB）；保留历史日志、源码和 CMake 信息：

`build`、`build-asan`、`build-tsan`、`build-bx-asan`、`build-bx-fctx`、`build-bx-fctx-asan`、`build-bx-fctx-rel`、`build-bx-fctx-tests`。

未清理运行 YAML、数据库、Demo 状态、旧测试日志或仓库外用户数据。`git diff --check` 发现的 `src/bronx/env/src/thread.cpp` 12 行 CRLF 空白问题属于已有修改，本轮不改其格式。

日志超时与集成断言失败留下的 5 个本轮临时日志目录已移入相应 `build-kernel-*` 目录保存；没有删除首次失败证据。四份 `api_gw/bin/*.yml` 和 `api_gw/bin/db/hub.db` 的 SHA-256 与本轮基线一致。

最终没有本轮构建、测试或 GDB 进程残留，`/tmp/bronx_kernel_*` 目录已清空；磁盘仍有约 1.1 GiB 可用。本轮修改范围的 `git diff --check` 通过，已有 `thread.cpp` 格式告警保持原状。
