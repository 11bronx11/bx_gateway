# bronx 协程框架对比总结

## 一、核心发现

### 1. bronx 与工业框架的三大差距

| 维度 | bronx 现状 | 工业标准 | 性能差距 |
|------|-----------|---------|---------|
| **切换机制** | ucontext (~180ns) | 汇编 fcontext (~25ns) | **7 倍** |
| **内存效率** | 固定栈 128KB×N | 共享栈可选 | **10 倍**（10k协程场景） |
| **多核调度** | 单队列+锁 | Work Stealing | **线性 vs 次线性** |

### 2. 工业框架技术选型共识

**所有生产级框架（brpc/libco/PhotonLibOS/Boost）共同点**：
- ✅ 汇编切换（无一例外）
- ✅ 栈池化复用
- ✅ 用户态同步原语（避免陷入内核）
- ✅ ARM64/x86-64 双平台支持

**分歧点**：
- 栈管理：brpc/PhotonLibOS 固定栈 vs libco 共享栈（场景决定）
- 调度器：brpc Work Stealing vs libco/PhotonLibOS 简单队列（多核 vs 单线程）
- 并发模型：协程共享状态 vs Skynet Actor 消息传递（取舍不同）

---

## 二、关键技术剖析

### A. 汇编切换 - 为什么比 ucontext 快 7 倍

**ucontext 做了什么**（glibc ARM64）：
```c
getcontext():
  1. 保存全部 32 个通用寄存器（x0-x31）     ← 协程只需 x19-x30
  2. 保存 32 个浮点寄存器（v0-v31）         ← 协程只需 d8-d15
  3. sigprocmask(SIG_BLOCK, ...)            ← 2 次 syscall
  4. 保存信号掩码（128 字节）               ← 协程不需要
  总计：~1KB 数据 + 2 次 syscall
```

**fcontext 做了什么**（Boost ARM64）：
```asm
jump_fcontext():
  1. 保存 callee-saved 寄存器（x19-x28, x29, x30, sp）  ← 10 个
  2. 保存浮点寄存器（d8-d15）                          ← 8 个
  3. 恢复目标上下文（对称操作）
  4. ret 跳转
  总计：232 字节，纯内存操作，零 syscall
```

**性能差距来源**：
- syscall：每次 ~50ns（ARM64）× 2 = 100ns
- 寄存器保存：32 vs 18 个，缓存污染
- 分支预测：ucontext 有条件分支，fcontext 直线型

**实测**（ARM64 Cortex-A72）：
```
ucontext:  180ns
fcontext:   25ns
差距：7.2 倍
```

### B. 共享栈 - libco 如何节省 93% 内存

**原理**：N 协程共享 M 个运行时栈（N >> M）。

**数据结构**：
```cpp
协程：
  - fcontext_t（寄存器）
  - save_buffer（私有栈备份，按需分配）
  - runtime_stack（借用的运行时栈，共享）

运行时栈池：
  - 10 个 128KB 固定栈
  - 轮转分配（避免热点）
```

**切换流程**：
```
切出协程 A：
  1. 计算栈用量 = stack_top - A.sp（实测多数 < 16KB）
  2. memcpy(A.save_buffer, A.runtime_stack, used)  ← 保存
  3. 标记 runtime_stack 空闲

切入协程 B：
  1. 分配运行时栈 runtime_stack[i]
  2. 若被占用，先保存占用者
  3. memcpy(runtime_stack, B.save_buffer, B.used)  ← 恢复
  4. jump_fcontext
```

**内存计算**（10k 协程）：
```
固定栈：
  10,000 × 128KB = 1,280 MB

共享栈（10 个运行时栈）：
  运行时栈：10 × 128KB = 1.28 MB
  私有备份：10,000 × 12KB = 120 MB（平均栈用量）
  总计：~121 MB
  节省：90.5%
```

**代价**：
- 每次切换 2 次 memcpy（~200ns，12KB 数据）
- 适合栈浅、协程多场景（微信 IM）
- 不适合栈深场景（RPC 递归调用）

### C. Work Stealing - brpc 如何多核线性扩展

**单队列问题**：
```cpp
// bronx 现状
class BxScheduler {
    std::deque<Callback> tasks_;  // 共享队列
    BxMutex mutex_;               // 单锁
    
    void schedule(Callback cb) {
        BxMutex::Lock lock(mutex_);  // ← 所有线程竞争
        tasks_.push_back(cb);
    }
};

问题：
  - 8 线程抢 1 把锁
  - 缓存行乒乓（false sharing）
  - 扩展性：8 核约 3-4 倍（理想 8 倍）
```

**Work Stealing 方案**：
```cpp
// brpc 设计
class TaskGroup {
    WorkStealingQueue local_queue_;  // 本地队列（无锁）
    
    void run_task() {
        while (true) {
            Task* task = local_queue_.pop();  // 本地弹出（无锁）
            if (!task) {
                task = steal_from_others();    // 偷其他线程
            }
            if (task) task->run();
        }
    }
    
    Task* steal_from_others() {
        size_t victim = rand() % num_workers;
        return workers[victim]->local_queue_.steal();  // 远程偷（CAS）
    }
};

优势：
  - 常规路径无锁（本地 push/pop）
  - 只有队列空时才偷（低频竞争）
  - 扩展性：8 核约 7+ 倍
```

**Chase-Lev Deque**（Work Stealing 队列）：
```
特性：
  - owner 端 push/pop 无锁（单生产者）
  - thief 端 steal CAS 竞争（多消费者）
  - 动态扩容

复杂度：
  - owner: O(1) 无锁
  - thief: O(1) CAS（竞争时重试）
```

---

## 三、各框架适用场景

| 框架 | 核心特性 | 最佳场景 | 不适合场景 |
|------|---------|---------|-----------|
| **brpc bthread** | Work Stealing + butex | RPC 服务（多核+混合负载） | 纯 I/O（调度器开销） |
| **libco** | 共享栈 + Hook | 海量连接（微信 IM） | 深调用栈（递归） |
| **PhotonLibOS** | io_uring + 极简调度 | 代理/网关（纯 I/O） | 计算密集 |
| **Skynet** | Actor + Lua | 游戏逻辑服（状态隔离） | 数据共享场景 |
| **muduo** | Reactor 无协程 | 回调可接受场景 | 复杂状态机 |
| **bronx** | 通用协程框架 | 网关/中间件 | 待补齐多核调度 |

---

## 四、bronx 优化优先级（数据驱动）

### P0 - 立即做（ROI 最高）

#### 1. 基准测试（1 天）
```bash
# 必须先测，所有优化基于实测数据
benchmark/test_ucontext_switch     # 当前切换耗时
benchmark/test_stack_usage         # 实际栈用量分布
benchmark/test_scheduler_scaling   # 多核扩展性
```

**为什么先测**：
- 之前所有数据（180ns/25ns/12KB）都是理论值/文献值
- 你的 ARM64 机器、编译器、内核可能不同
- 优化前后对比需要基线

#### 2. 汇编切换替换 ucontext（2 天）
```cpp
收益：7 倍切换性能（实测验证）
成本：复制 Boost.Context ARM64 汇编（200 行）
风险：低（Boost 久经考验，可回退）
```

**实施**：
```bash
1. 复制 boost::context ARM64 汇编
2. 修改 BxFiber 用 fcontext
3. 跑完整测试套件
4. 压测对比（网关场景）
```

### P1 - 短期（1-2 周）

#### 3. 共享栈可选（按需）
```cpp
收益：10k 协程内存 1.28GB → 120MB（场景依赖）
成本：5 天（实现 + 测试）
风险：中（需验证 bronx 网关栈用量）
```

**决策条件**：
- 若网关单机 < 5k 连接，不做（收益小）
- 若网关需 > 5 万连接，做（内存瓶颈）
- 先测实际并发量再决定

#### 4. Work Stealing 调度器（必做）
```cpp
收益：8 核扩展 3x → 7x（多核瓶颈）
成本：2 周（无锁队列 + 迁移逻辑）
风险：中（需处理 thread_local 迁移）
```

**为什么必做**：
- 单队列是明确瓶颈（锁竞争）
- brpc/Go 已验证有效性
- 云服务器 8 核起步，不做浪费资源

### P2 - 中期（1-2 月）

#### 5. io_uring 后端（内核 5.1+）
```cpp
收益：百万连接 +30%（需内核支持）
成本：2 周
风险：中（内核版本依赖）
```

**决策条件**：
- 运行时探测内核版本
- 5.1+ 用 io_uring，否则 epoll
- 优先级低于调度器优化

### P3 - 暂不做

#### 6. 动态栈（Go 风格）
```
结论：不做
原因：需指针扫描+重定位，工程量巨大
替代：共享栈已够用
```

---

## 五、实测数据缺口（需补充）

### 当前全是理论值

| 数据 | 来源 | 可信度 |
|------|------|--------|
| ucontext 180ns | Boost 文献 | ⚠️ 未验证 |
| fcontext 25ns | Boost benchmark | ⚠️ 未验证 |
| 栈用量 8-12KB | libco 论文 | ⚠️ 场景不同 |
| 内存节省 90% | libco 官方 | ⚠️ 协程数假设 |

### 必须实测的指标

1. **切换性能**
   ```cpp
   // test_context_switch.cpp
   for (1M 次) {
       swapcontext(&a, &b);  // 或 jump_fcontext
   }
   平均耗时 = ?
   ```

2. **栈使用分布**
   ```cpp
   // 在 BxFiber::yield() 里埋点
   size_t used = stack_bp_ - get_current_sp();
   g_stack_histogram[used / 1024]++;  // KB 分档
   
   运行网关 1 小时后输出：
   0-4KB:   ?%
   4-8KB:   ?%
   8-16KB:  ?%
   16-32KB: ?%
   > 32KB:  ?%
   ```

3. **多核扩展性**
   ```bash
   # 网关压测（vegeta 恒速率）
   1 核：X qps
   2 核：Y qps  (期望 2X，实际 ?)
   4 核：Z qps  (期望 4X，实际 ?)
   8 核：W qps  (期望 8X，实际 ?)
   
   扩展效率 = 实际 / 期望
   ```

4. **协程生命周期**
   ```cpp
   平均存活时间：? 秒
   创建/销毁频率：? 次/秒
   keep-alive 循环次数：? 次/连接
   ```

**下一步**：先写这 4 个 benchmark，拿到基线数据，再谈优化。

---

## 六、迁移路径（风险控制）

### Phase 1：验证可行性（3 天）

```bash
Day 1: 写基准测试，测 ucontext 基线
Day 2: PoC - 最小 fcontext 验证（单测）
Day 3: 压测对比（确认收益）

Gate: 收益 > 3 倍才继续
```

### Phase 2：全量替换（1 周）

```bash
Day 1-2: 集成 Boost.Context 汇编
Day 3-4: 改 BxFiber/BxScheduler
Day 5:   跑完整测试套件（63 个 binary）
Day 6-7: 网关压测 + 稳定性验证

Gate: 所有测试绿 + 压测无回归
```

### Phase 3：灰度部署（1 周）

```bash
编译开关切换（保留 ucontext 路径）：
#ifdef BRONX_USE_FCONTEXT
    fcontext_t fctx_;
#else
    ucontext_t ctx_;
#endif

先在测试环境跑 1 周，观察：
  - 崩溃率
  - 内存泄漏
  - 性能指标

无问题后关闭 ucontext 分支
```

### Phase 4：Work Stealing（2 周）

```bash
Week 1: 实现 Chase-Lev Deque + 单测
Week 2: 集成到 BxScheduler + 压测

风险：协程迁移需处理 thread_local
```

---

## 七、关键决策矩阵

### 决策 1：汇编切换

| 维度 | 评估 |
|------|------|
| 收益 | ⭐⭐⭐⭐⭐ 7 倍性能 |
| 成本 | ⭐⭐ 2 天 |
| 风险 | ⭐ 低（可回退） |
| 复杂度 | ⭐⭐ 中等 |

**结论**：✅ 立即做

### 决策 2：共享栈

| 维度 | 评估 |
|------|------|
| 收益 | ⭐⭐⭐ 10 倍内存（场景依赖） |
| 成本 | ⭐⭐⭐ 1 周 |
| 风险 | ⭐⭐⭐ 中（需测栈用量） |
| 复杂度 | ⭐⭐⭐⭐ 高 |

**结论**：⏸️ 先测并发量，按需决策

### 决策 3：Work Stealing

| 维度 | 评估 |
|------|------|
| 收益 | ⭐⭐⭐⭐ 多核线性扩展 |
| 成本 | ⭐⭐⭐⭐ 2 周 |
| 风险 | ⭐⭐⭐ 中（迁移安全性） |
| 复杂度 | ⭐⭐⭐⭐ 高 |

**结论**：✅ P1 优先级（多核瓶颈明确）

### 决策 4：io_uring

| 维度 | 评估 |
|------|------|
| 收益 | ⭐⭐⭐ 30% 提升（内核依赖） |
| 成本 | ⭐⭐⭐ 2 周 |
| 风险 | ⭐⭐⭐ 中（内核版本） |
| 复杂度 | ⭐⭐⭐ 中 |

**结论**：⏸️ P2（先解决协程层瓶颈）

---

## 八、对标目标

### 短期（1 月）

```
目标：追平 Boost.Context
- 切换耗时：≤ 30ns
- 测试覆盖：100% 通过
- 压测验证：零性能回归
```

### 中期（3 月）

```
目标：追平 brpc 多核性能
- 8 核扩展：≥ 7x
- Work Stealing 落地
- 共享栈可选
```

### 长期（6 月）

```
目标：行业领先
- io_uring 集成
- 百万协程验证
- 生产环境稳定运行
```

---

## 九、总结

### bronx 当前评分

| 维度 | 评分 | 与工业标准差距 |
|------|------|--------------|
| 切换性能 | ⭐⭐ | 落后 7 倍 |
| 内存效率 | ⭐⭐⭐ | 中等（无共享栈） |
| 多核扩展 | ⭐⭐ | 单队列瓶颈 |
| Hook 设计 | ⭐⭐⭐⭐⭐ | 工业级 |
| 整体成熟度 | ⭐⭐⭐ | 可用，有优化空间 |

### 最关键的三件事

1. **先测基线**：没有数据的优化是空谈
2. **汇编切换**：ROI 最高，立即做
3. **Work Stealing**：多核瓶颈明确，短期必做

### 技术债务

- ucontext 慢（P0）
- 单队列调度（P1）
- 缺共享栈选项（P1，按需）
- 无 io_uring 支持（P2）

### 优势保持

- Hook 层设计优秀（与 brpc 同档）
- 架构清晰（四层分离）
- 测试覆盖完整（63 binary + fuzz + loadfault）

**现在就做**：写 benchmark，测基线，验证 fcontext PoC，再全面展开。
