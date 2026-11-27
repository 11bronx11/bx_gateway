# Bronx 业务抽象与外围设施回归 — 2026-09-20

当前验证范围内，Socket、SocketStream、TcpServer、Application、配置与日志链路通过回归。发现并修复四处配置/重载问题；没有修改本轮范围之外的协程调度、Reactor 或网络实现。最终矩阵与重复阶段共 268/268 次顶层测试进程执行通过，首次失败证据另行保留，不算作首次全绿。

机器可读索引：[FRAMEWORK_ABSTRACTION_RESULTS_2026-09-20.json](FRAMEWORK_ABSTRACTION_RESULTS_2026-09-20.json)。当前源码和测试输入 SHA-256：`354fffcbbfa93c97c63c8e5a27225993972794063bc94b8e2712504d9e14b823`。

## 实测问题与修复

| 问题 | 复现证据 | 修复后的行为 |
|---|---|---|
| 非法 scheduler.mode 转换失败，Application 仍调用 onReload | 真实 SIGHUP 子进程 4/4 失败；`build-kernel-rel/abstraction-validation-fqba909q/` | LoadFromYaml 返回各注册项转换是否成功；Application 初始化拒绝错误配置，重载失败不调用成功钩子 |
| onReload 抛异常逃出信号线程，进程 terminate | 真实 SIGHUP 子进程 4/4 失败，process.log 保存 runtime_error 诊断；`build-kernel-rel/abstraction-validation-_ru76d93/` | 捕获标准和非标准异常、记录错误，进程继续服务，可再次 reload 和正常停机 |
| bool 配置使用 boost lexical_cast，拒绝 YAML true/false | 加强加载失败传播后，既有 test_app_env_config 失败；`build-kernel-rel/abstraction-validation-akeogsh3/test_app_env_config-none-1.log` | 明确支持 YAML bool，同时保留 0/1；非法文本仍失败并保留原值 |
| 六类容器配置收到标量/null 被接受为空容器 | `build-kernel-rel/config-contracts-before.log`；与 bool 问题合计 27/86 断言失败 | vector/list/set/unordered_set 要求 sequence，map/unordered_map 要求 map；错误形状不清空原值，显式 []/{} 仍可清空 |

产品改动仅在 `src/bronx/env/include/config.h`、`src/bronx/env/src/config.cpp`、`src/bronx/misc/include/app.h`、`src/bronx/misc/src/app.cpp`。

接口变化：`BxConfig::LoadFromYaml(const YAML::Node&)` 返回值从 void 改成 bool。现有忽略返回值的普通调用仍可编译；按旧 void 函数指针类型使用的调用方需要调整，外部用户应重新编译。配置依旧逐项生效：转换失败项保留旧值，其他已成功项不回滚；未知键依旧跳过。监听器执行发生在赋值之后，监听器失败也不提供回滚保证。`logs: null` 等错误容器形状现在会失败，清空应显式写 `logs: []`。

## 业务抽象覆盖

| 范围 | 本轮执行内容 |
|---|---|
| Socket | 既有模块测试 262 条检查：IPv4/IPv6 TCP、UDP、Unix UDP、工厂、选项、超时、地址、close、reconnect、取消、错误路径、ByteArray 收发；本机 IPv6 未跳过 |
| Stream/SocketStream | 新增真实已连接 SocketStream 的 readExact/writeExact；ByteArray 节点数超过 IOV_MAX；内容与游标检查；部分读取后 EOF/超时/取消；空长度、空剩余数据；owning/non-owning 析构和显式 close |
| 写背压 | 小发送缓冲与 512 KiB 内容，主动等待 EV_OUT；一个 worker 上定时器仍前进，随后 native reader 读完并比对完整内容 |
| TcpServer | 原有连接限额、stop/drain、绑定部分失败、生命周期钩子异常测试；新增独立 accept/I/O manager 且使用不同调度模式，八次重新 bind/start/drain，同步检查连接钩子与登记计数；accept 投递失败和业务分发失败的清理 |
| 资源收敛 | 新网络抽象进程正常返回前，FD 和活跃 Fiber 回到测试基线；关闭钩子允许 yield 且 waitDrain 包含其完成 |
| Config | bool、六类容器合法/错误输入、序列化往返、类型冲突、非法键、未知键、YAML 大写键、监听器自删除/重入读取、重复值、Visit 重入，以及一个写者和四个读者并发 |
| Log | 级别、JSON、采样、继承；并发 formatter/appender/级别/同步异步切换；队列压力、FATAL/flush、旧 appender 保活和退出刷盘；配置与日志集成测试 |
| Application | 配置来源与优先级、生命周期 hook 顺序/异常、重复/提前 stop；真实框架进程的启动失败、reload、服务不中断和信号退出 |

新增 `test_net_abstractions.cpp`、`test_config_contracts.cpp`、`test_framework_app.cpp` 和 runner `check_abstractions.py`。现有 `test_tcp_server_lifecycle.cpp` 的固定端口改为 bind :0 后读取端口，避免与其他服务冲突。

## 真实信号与配置生效契约

`test_framework_app` 是独立的 BxApplication 派生应用，业务只提供简单 TCP 请求响应。Python 父进程写隔离 YAML、发起真实 socket 请求并发送 POSIX 信号；没有使用网关业务或直接调用 reload 冒充 SIGHUP。

每个完整应用场景验证：

- 三个并发客户端逐条核对响应序号，跨越四轮日志配置更新；控制连接持续保持。
- INFO → DEBUG → WARN → INFO，各阶段按唯一 marker 检查级别过滤和恰好一次落盘；更换日志文件，async → sync → async；相同配置重复重载不重复添加输出。
- shared ↔ work_stealing 后，新建 IoManager 使用新模式并执行任务；既有 IoManager 模式不变且原 TCP 链路继续工作。
- 修改 cpu_pool.threads 后，已经创建的 CPU pool 不扩缩容；修改 tcp_server.recv_timeout 后，已创建 server 和现有连接保持原值。
- 非法 YAML、缺失文件、非法调度模式均报告重载失败；恢复合法配置后重载成功；标准/非标准 onReload 异常被记录，随后仍可重载。
- SIGTERM 和 SIGINT 分别覆盖；SIGINT 路径额外在停机前紧邻发送 SIGHUP。停止时保留一个阻塞 recv 的连接，确认连接关闭、stop hook 恰好一次且顺序正确、CPU pool 在第二阶段前排干、最终异步日志落盘、进程 exit 0。
- 单文件/目录配置的五类启动失败场景：缺失、语法错误、类型错误，以及目录内语法/类型错误文件；均 exit 2，未启动服务器。

最终矩阵和重复阶段共运行 80 个上述完整信号应用进程。它们属于功能与竞争回归，不是持续负载或容量测试。相邻普通信号可能合并或按内核优先级接收；测试不要求每次 kill(SIGHUP) 都单独形成一次 reload。

## 执行结果与复跑

环境：Linux AArch64；GCC 普通 Debug/RelWithDebInfo，Clang ASan/UBSan 和 TSan。直接运行 build 树测试；每次构建 `--parallel 1`，SAN 使用各自独立输出后缀。测试程序正常返回的路径启用 ASan 泄漏检查；旧生命周期 fork/_exit 子用例不能据此视为执行了 LSan。

| 构建 | 功能矩阵 | 关键重复 | 合计 |
|---|---:|---:|---:|
| RelWithDebInfo | 30/30 + 启动失败 5/5 | 40/40 | 75/75 |
| Debug | 35/35 | 40/40 | 75/75 |
| ASan/UBSan | 35/35 | 24/24 | 59/59 |
| TSan | 35/35 | 24/24 | 59/59 |

关键重复每轮为网络抽象双模式、核心生命周期双模式、框架信号应用双模式 × SIGTERM/SIGINT，共 8 次。普通构建各 5 轮，SAN 各 3 轮。完整矩阵包括 6 个网络目标双模式、14 个支持目标、5 个启动失败场景、4 个完整信号应用。支持目标不机械乘以调度模式。

SAN 所有执行均 exit 0 或启动失败场景约定的 exit 2，未出现 ASan/LSan/UBSan/TSan 诊断。本轮没有重跑检测器负向自检探针。前置旧目标基线 21/21 与修复前复现不计入 268。

```bash
python3 test/bronx/check_abstractions.py build-kernel-rel --stage full
python3 test/bronx/check_abstractions.py build-kernel-rel --stage repeat --rounds 5 --no-build
python3 test/bronx/check_abstractions.py build-kernel-debug --stage full
python3 test/bronx/check_abstractions.py build-kernel-debug --stage repeat --rounds 5 --no-build
python3 test/bronx/check_abstractions.py build-kernel-asan --stage full
python3 test/bronx/check_abstractions.py build-kernel-asan --stage repeat --rounds 3 --no-build
python3 test/bronx/check_abstractions.py build-kernel-tsan --stage full
python3 test/bronx/check_abstractions.py build-kernel-tsan --stage repeat --rounds 3 --no-build
```

Rel 功能矩阵在新增五类启动错误入口前已执行 30/30，后用 `--stage startup --no-build` 补 5/5；最终 runner 的 full 一次运行 35 项。仅测试 runner 在两次间变化，产品源码相同。逐轮路径、源码哈希和错误记录见 JSON 索引，各目录保留 build.log、测试输出、框架进程配置/日志/响应观测和退出状态。

## 边界与收尾

- 调度模式热更新只改变新实例的默认模式，不支持在线替换已有调度队列；CPU pool 线程数和 TcpServer 默认超时也有各自的创建时生效边界。
- 配置不是整个 YAML 的原子事务；并发调用多个 reload、完整日志输出集合的原子替换与热更新窗口中每条并发日志零丢失，不在本轮证明范围。
- TcpServer drain 会取消现有 socket 等待；不能称为业务请求全部成功完成后才停。任意 CPU 工作的强制取消/全局停机硬 deadline 未增加。
- 没有跑网关/IP-ban/Demo、TLS 业务链路、原生 x86-64、资源耗尽全量故障注入、高核数或长时间容量测试。此前记录的 TSan offload 偶发超时不属于本轮目标，仍不能宣布已解决。
- 四份 `api_gw/bin/*.yml` 和 `api_gw/bin/db/hub.db` SHA-256 与本轮基线一致；未部署或重建产品 gw/hub/banctl。已有未提交修改保持原状。
- 本轮目标文件的 diff 空白检查通过，新文件无尾随空白。收尾无本轮构建/测试进程残留，`/tmp/bronx_abstraction*` 已由测试清理；首次失败证据保留于 build 目录。
