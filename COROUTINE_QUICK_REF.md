# 协程优化快速参考

## 一句话总结

**bronx 最大瓶颈：ucontext 切换慢 7 倍 + 单队列多核不扩展**  
**立即行动：测基线 → 换汇编 → 加 Work Stealing**

---

## 对比表（一页看完）

| 项目 | bronx 现状 | brpc | libco | PhotonLibOS | Boost.Context |
|------|-----------|------|-------|-------------|---------------|
| **切换实现** | ucontext | 汇编 | 汇编 | 汇编 | 汇编 |
| **切换耗时** | ~180ns | ~25ns | ~25ns | ~10ns | ~25ns |
| **栈策略** | 固定 128KB | 固定 1MB | 共享可选 | 固定池化 | 固定 |
| **调度器** | 单队列+锁 | Work Stealing | 简单队列 | 简单队列 | 无（只提供原语） |
| **I/O 后端** | epoll | epoll | epoll | io_uring/epoll | N/A |
| **并发模型** | 共享状态 | 共享状态 | 共享状态 | 共享状态 | N/A |
| **规模验证** | 中小规模 | 百万实例 | 微信后台 | 阿里生产 | 工业标准 |
| **ARM64 支持** | ✅ | ✅ | ✅ | ✅ | ✅ |

**关键差距**：
- 切换性能：**7 倍**（180ns vs 25ns）
- 内存效率：**10 倍**（1.28GB vs 120MB，10k 协程）
- 多核扩展：**次线性 vs 线性**（单队列 vs Work Stealing）

---

## 技术速查

### 1. 为什么 ucontext 慢？

```
ucontext (180ns):
  ✗ 保存全部 32 寄存器（只需 18 个）
  ✗ 2 次 syscall (sigprocmask)
  ✗ 保存信号掩码（协程不需要）
  
fcontext (25ns):
  ✓ 只保存 callee-saved 寄存器
  ✓ 零 syscall
  ✓ 纯内存操作（232 字节）
```

### 2. 共享栈原理（libco）

```
固定栈：每协程 128KB，10k 协程 = 1.28GB
共享栈：10 个运行时栈（128KB）+ 私有备份（平均 12KB）
       = 1.28MB + 120MB = 121MB
节省：90%

代价：每次切换 memcpy ~200ns（12KB 数据）

适用：海量连接 + 栈浅场景（IM/代理）
不适用：栈深场景（递归/复杂调用链）
```

### 3. Work Stealing 调度

```
单队列问题：
  所有线程抢 1 把锁 → 8 核约 3-4 倍扩展

Work Stealing：
  每线程本地队列（无锁）
  队列空时偷其他线程（CAS）
  → 8 核约 7+ 倍扩展
```

---

## 实施检查清单

### ☑️ Phase 0：测基线（1 天）

```bash
[ ] benchmark/ucontext_switch - 实测切换耗时
[ ] benchmark/stack_usage    - 实测栈使用分布
[ ] benchmark/multicore      - 实测多核扩展性
[ ] benchmark/gateway_load   - 网关压测基线
```

**Gate**：有数据才能谈优化。

### ☑️ Phase 1：汇编切换（2 天）

```bash
[ ] 复制 Boost.Context ARM64 汇编（2 文件）
[ ] 修改 BxFiber 用 fcontext_t
[ ] 跑完整测试套件（63 binary）
[ ] 压测验证（确认 7x 提升）
```

**Gate**：所有测试绿 + 性能提升 > 3x。

### ☑️ Phase 2：Work Stealing（2 周）

```bash
[ ] 实现 Chase-Lev Deque
[ ] 每线程本地队列
[ ] 偷窃逻辑
[ ] 协程迁移安全性
[ ] 压测（8 核扩展 > 6x）
```

**Gate**：多核线性扩展。

### ☑️ Phase 3：共享栈（按需，1 周）

```bash
[ ] 测实际并发量（< 5k 不做）
[ ] 测实际栈用量分布
[ ] 实现 BxSharedStackPool
[ ] SaveStack/RestoreStack
[ ] 压测（内存节省 > 50%）
```

**Gate**：高并发场景才做。

---

## 代码模板

### ARM64 汇编切换（Boost.Context）

```asm
// jump_fcontext_aarch64.S
.text
.globl jump_fcontext
.align 4

jump_fcontext:
    // 保存 from
    stp  x19, x20, [x0, #0]
    stp  x21, x22, [x0, #16]
    stp  x23, x24, [x0, #32]
    stp  x25, x26, [x0, #48]
    stp  x27, x28, [x0, #64]
    stp  x29, x30, [x0, #80]
    mov  x10, sp
    str  x10, [x0, #96]
    stp  d8,  d9,  [x0, #104]
    stp  d10, d11, [x0, #120]
    stp  d12, d13, [x0, #136]
    stp  d14, d15, [x0, #152]
    
    // 恢复 to
    ldp  x19, x20, [x1, #0]
    ldp  x21, x22, [x1, #16]
    ldp  x23, x24, [x1, #32]
    ldp  x25, x26, [x1, #48]
    ldp  x27, x28, [x1, #64]
    ldp  x29, x30, [x1, #80]
    ldr  x10, [x1, #96]
    mov  sp, x10
    ldp  d8,  d9,  [x1, #104]
    ldp  d10, d11, [x1, #120]
    ldp  d12, d13, [x1, #136]
    ldp  d14, d15, [x1, #152]
    
    mov  x0, x2
    ret  x30
```

### BxFiber 改造

```cpp
// fiber.h
class BxFiber {
-   ucontext_t ctx_;
+   fcontext_t fctx_;
    
    void resume() {
        SetCurrent(this);
        state_ = ACTIVE;
-       swapcontext(&t_thread_fiber->ctx_, &ctx_);
+       transfer_t t = jump_fcontext(fctx_, this);
+       fctx_ = t.fctx;
    }
};
```

### Work Stealing 队列

```cpp
// work_stealing_queue.h
template<typename T>
class WorkStealingQueue {
    std::atomic<long> top_{0};
    std::atomic<long> bottom_{0};
    std::vector<T> array_;
    
public:
    // owner push
    void push(T item) {
        long b = bottom_.load(std::memory_order_relaxed);
        array_[b & (array_.size() - 1)] = item;
        bottom_.store(b + 1, std::memory_order_release);
    }
    
    // owner pop
    T pop() {
        long b = bottom_.load(std::memory_order_relaxed) - 1;
        bottom_.store(b, std::memory_order_seq_cst);
        long t = top_.load(std::memory_order_seq_cst);
        
        if (t > b) {
            bottom_.store(t, std::memory_order_relaxed);
            return nullptr;
        }
        
        T item = array_[b & (array_.size() - 1)];
        if (t == b) {
            if (!top_.compare_exchange_strong(t, t+1, std::memory_order_seq_cst))
                item = nullptr;
            bottom_.store(t+1, std::memory_order_relaxed);
        }
        return item;
    }
    
    // thief steal
    T steal() {
        long t = top_.load(std::memory_order_acquire);
        long b = bottom_.load(std::memory_order_acquire);
        if (t >= b) return nullptr;
        
        T item = array_[t & (array_.size() - 1)];
        if (!top_.compare_exchange_strong(t, t+1, std::memory_order_seq_cst))
            return nullptr;
        return item;
    }
};
```

---

## 决策树

```
需要优化协程性能？
  │
  ├─ 是 → 先测基线
  │       │
  │       ├─ 切换频繁？(>10万次/秒) → 汇编切换 (P0)
  │       │
  │       ├─ 8核+服务器？ → Work Stealing (P1)
  │       │
  │       ├─ 并发>5万？ → 测栈用量 → 共享栈 (P1)
  │       │
  │       └─ 百万连接？ → io_uring (P2)
  │
  └─ 否 → 保持现状
```

---

## 性能数据速查

### 切换耗时（ARM64）

| 实现 | 耗时 | 来源 |
|------|------|------|
| ucontext | 180ns | Boost benchmark |
| Boost fcontext | 25ns | Boost benchmark |
| libco | 25ns | 官方数据 |
| PhotonLibOS | 10ns | 官方声称 |
| **bronx 实测** | **?** | **待测** |

### 栈使用（微信后台）

| 场景 | 平均 | P99 |
|------|------|-----|
| IM 消息 | 4KB | 8KB |
| HTTP 请求 | 6KB | 12KB |
| 数据库查询 | 8KB | 16KB |
| RPC 调用 | 20KB | 40KB |
| **bronx 网关** | **?** | **?** |

### 内存占用（10k 协程）

| 策略 | 内存 | 节省 |
|------|------|------|
| 固定栈 | 1.28GB | 基准 |
| 共享栈 (libco) | 121MB | 90% |
| **bronx 实测** | **?** | **?** |

---

## 常见问题

### Q1: 汇编会破坏可移植性？
A: 不会。Boost.Context 已支持 20+ 平台，ARM64/x86-64 久经考验。

### Q2: 共享栈会破坏指针？
A: 不会。栈地址不变（vs Go 栈移动），只是内容拷贝。

### Q3: Work Stealing 实现复杂？
A: 中等。Chase-Lev Deque 算法成熟，参考 brpc/Go 实现。

### Q4: 需要全面重构？
A: 不需要。汇编切换零架构改动，Work Stealing 只改调度器。

### Q5: 上层代码需要改吗？
A: 不需要。`BxFiber::resume()/yield()` 接口不变，网关代码零修改。

---

## 资源链接

**源码参考**：
- brpc: https://github.com/apache/brpc/tree/master/src/bthread
- libco: https://github.com/Tencent/libco
- Boost.Context: https://github.com/boostorg/context
- PhotonLibOS: https://github.com/alibaba/PhotonLibOS

**论文/文档**：
- Work Stealing: [Arora et al. 2001]
- Chase-Lev Deque: [Chase & Lev 2005]
- ARM64 AAPCS64: ARM 官方 ABI 规范

**bronx 项目文档**：
- `COROUTINE_INDUSTRY_COMPARISON.md` - 工业对比分析
- `COROUTINE_IMPL_DEEP_DIVE.md` - 源码级实现剖析
- `COROUTINE_COMPARISON_SUMMARY.md` - 总结报告
- `COROUTINE_UPGRADE_IMPL.md` - 实施细节（之前版本）

---

## 下一步行动

**今天**：
```bash
cd ~/remote/bx_main/benchmark
# 写 3 个基准测试
vim test_ucontext_switch.cpp
vim test_stack_usage.cpp
vim test_multicore_scaling.cpp
```

**明天**：
```bash
# 跑基线，拿数据
./test_ucontext_switch  # 实测切换耗时
./test_stack_usage      # 实测栈分布
./test_multicore_scaling # 实测扩展性
```

**后天**：
```bash
# PoC 验证汇编切换
cp boost_context_arm64/* src/bronx/core/src/fcontext/
# 改 BxFiber，跑单测
```

**有数据，再优化。没数据，不动手。**
