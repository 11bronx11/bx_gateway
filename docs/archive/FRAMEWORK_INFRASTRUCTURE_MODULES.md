# 工业级框架前置层完整清单

## 目的

列出单机应用框架的"前置层/基础设施层"应该有哪些模块，对比 bronx 现状，找出缺失部分。

---

## 一、完整模块清单（工业标准）

### 已有模块（bronx ✅）

1. **配置管理**（BxConfig）
2. **日志系统**（BxLogger）
3. **线程管理**（BxThread）
4. **锁原语**（BxMutex/BxRwMutex/BxSpinLock）
5. **单例模式**（Singleton）
6. **启动框架**（BxApplication）
7. **工具函数**（Backtrace/GetThreadId 等）

### 缺失模块（bronx ❌）

8. **定时器管理**（Timer Wheel）
9. **崩溃处理器**（Crash Handler）
10. **命令行解析**（CmdLine Parser）
11. **性能分析器**（CPU/Memory Profiler）
12. **对象池**（Object Pool）
13. **内存池**（Memory Pool）
14. **插件系统**（Plugin Loader）
15. **环境变量管理**（Env Wrapper）

---

## 二、各模块详细对比

### 8. 定时器管理（Timer Wheel）

#### 工业实现

**来源**：[Timing Wheel 论文](https://www.cs.columbia.edu/~nahum/w6998/papers/sosp87-timing-wheels.pdf) / [Netty HashedWheelTimer](https://dev.to/frosnerd/hashed-wheel-timers-5bo9)

**什么是 Timer Wheel**：
```
环形数组，每个槽代表一个时间刻度（如 100ms）
定时器按到期时间放入对应槽
时针转动，到期槽的定时器触发

性能：O(1) 添加/删除/触发
适合：大量定时器（> 1000 个）
```

**典型场景**：
- 连接超时（HTTP keep-alive 30s）
- 请求超时（RPC 调用 3s）
- 心跳检测（每 10s 发一次）
- 延迟任务（5s 后重试）

**brpc 实现**：
```cpp
// brpc/src/bthread/timer_thread.cpp
class TimerThread {
    // 最小堆管理定时器
    std::priority_queue<Timer> heap_;
    
    void run() {
        while (true) {
            auto next = heap_.top();
            sleep_until(next.expire_time);
            next.callback();
        }
    }
};
```

**Netty 实现**（更先进）：
```java
// HashedWheelTimer
class HashedWheelTimer {
    Bucket[] wheel;  // 512 个槽
    int tickDuration = 100;  // 每槽 100ms
    
    void add(timeout) {
        int ticks = timeout / tickDuration;
        int slot = (currentTick + ticks) % wheel.length;
        wheel[slot].add(timeout);
    }
}
```

**bronx 现状**：
```cpp
// BxTimerManager (src/bronx/core/timer.h)
class BxTimerManager {
    std::set<BxTimer::ptr> timers_;  // 红黑树，O(log N)
    
    void addTimer(callback, ms);
    uint64_t getNextTimer();  // 返回最近到期时间
};
```

**对比**：

| 维度 | 工业标准 | bronx |
|------|---------|-------|
| 数据结构 | Timer Wheel（O(1)）| 红黑树（O(log N)）|
| 性能 | 10 万定时器无压力 | 1 万以上性能下降 |
| 精度 | 可配（10ms-1s） | 毫秒级 |
| 适用场景 | 海量短定时器 | 少量定时器 |

**是否需要**：
- 网关场景：每连接一个 keep-alive 定时器，1 万连接 = 1 万定时器
- **建议补**（优先级 P1，3 天）

---

### 9. 崩溃处理器（Crash Handler）

#### 工业实现

**来源**：[Production crash debugging](https://stackoverflow.com/questions/22511798/debugging-crashes-in-production-environments)

**核心功能**：
```
1. 捕获崩溃信号（SIGSEGV/SIGABRT/SIGBUS）
2. 打印调用栈到文件
3. 记录崩溃上下文（寄存器/内存）
4. 可选生成 core dump
5. 发送告警通知
```

**典型实现**：
```cpp
// crash_handler.cpp
void crash_handler(int sig, siginfo_t* info, void* ctx) {
    // 1. 打开崩溃日志文件
    int fd = open("crash.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    
    // 2. 写入信号信息（async-signal-safe）
    write(fd, "Signal: ", 8);
    write_int(fd, sig);
    
    // 3. 打印调用栈
    void* bt[100];
    int n = backtrace(bt, 100);
    backtrace_symbols_fd(bt, n, fd);
    
    // 4. 恢复默认处理器，让它生成 core dump
    signal(sig, SIG_DFL);
    raise(sig);
}

// 注册
void install_crash_handler() {
    struct sigaction sa;
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}
```

**关键约束**：
- 信号处理器内只能用 async-signal-safe 函数
- 不能用 malloc/printf/LOG（会死锁）
- 只能用 write/backtrace_symbols_fd

**bronx 现状**：
```cpp
// util.h
void Backtrace(vector<string>& bt, int size, int skip);

// 但没有崩溃处理器
// 崩溃时不会自动打栈
```

**对比**：

| 维度 | 工业标准 | bronx |
|------|---------|-------|
| 自动捕获 | ✅ 信号处理器 | ❌ 无 |
| 打印栈 | ✅ 自动写文件 | ❌ 手动调用 |
| core dump | ✅ 可配置 | ✅ 系统默认 |
| 告警 | ✅ 可集成 | ❌ 无 |

**是否需要**：
- 生产环境崩溃时第一时间拿到栈
- **必须补**（优先级 P0，1 天）

**已补充**：根据 memory `gateway-crash-handler.md`，bronx 网关已加崩溃处理器并验证，但可能只在网关层，框架层（BxApplication）可能还没有。

---

### 10. 命令行解析（CmdLine Parser）

**已在前面文档分析过，优先级 P0，此处略。**

---

### 11. 性能分析器（CPU/Memory Profiler）

#### 工业实现

**来源**：[Google Cloud Profiler](https://cloud.google.com/profiler/docs/concept) / [brpc builtin profiler](https://github.com/apache/brpc)

**核心功能**：
```
1. CPU 火焰图（找热点函数）
2. 内存分配跟踪（找泄漏）
3. 运行时开关（无需重启）
4. HTTP 接口导出（/pprof/profile）
```

**brpc 实现**：
```cpp
// 内置 CPU profiler（基于 gperftools）
GET /pprof/profile?seconds=30  // 采样 30 秒
返回 pprof 格式文件

// 内置 heap profiler
GET /pprof/heap  // 当前堆快照

// 内置 contention profiler
GET /pprof/contention  // 锁竞争分析
```

**典型用法**：
```bash
# 1. 在线采样
curl http://localhost:9090/pprof/profile?seconds=30 > cpu.prof

# 2. 生成火焰图
go tool pprof -http=:8080 cpu.prof

# 3. 看到哪个函数 CPU 占用高
# 优化后重新采样对比
```

**bronx 现状**：
```cpp
// 无内置 profiler
// 要 profiler 只能外部工具：
perf record -g -p <pid>
perf report
```

**对比**：

| 维度 | brpc | bronx |
|------|------|-------|
| CPU profiler | ✅ 内置 | ❌ 外部 perf |
| Heap profiler | ✅ 内置 | ❌ 外部 valgrind |
| 运行时开关 | ✅ /pprof | ❌ 需重启 |
| 火焰图 | ✅ 一键生成 | ❌ 手动 |

**是否需要**：
- 性能优化时必需（找热点）
- 但**非前置层**，属于调试工具
- **优先级 P2**（可选，2 周）

---

### 12. 对象池（Object Pool）

#### 工业实现

**来源**：[Object Pool Pattern](https://en.wikipedia.org/wiki/Object_pool_pattern) / [游戏服务器实践](https://stackoverflow.com/questions/38356323)

**什么是对象池**：
```
预分配 N 个对象，复用避免频繁 new/delete
适合：高频创建销毁的小对象

典型场景：
- HTTP 请求对象（每秒数万次）
- 协程栈（创建销毁频繁）
- 数据包对象
```

**简单实现**：
```cpp
template<typename T>
class ObjectPool {
    std::vector<T*> pool_;
    std::mutex mutex_;
    
public:
    ObjectPool(size_t size) {
        for (size_t i = 0; i < size; ++i) {
            pool_.push_back(new T());
        }
    }
    
    T* acquire() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (pool_.empty()) return new T();  // 池空，新建
        T* obj = pool_.back();
        pool_.pop_back();
        return obj;
    }
    
    void release(T* obj) {
        obj->reset();  // 清理状态
        std::lock_guard<std::mutex> lk(mutex_);
        pool_.push_back(obj);
    }
};
```

**线程安全版本**（无锁）：
```cpp
template<typename T>
class ThreadLocalPool {
    static thread_local std::vector<T*> local_pool_;
    
public:
    T* acquire() {
        if (local_pool_.empty()) return new T();
        T* obj = local_pool_.back();
        local_pool_.pop_back();
        return obj;
    }
    
    void release(T* obj) {
        obj->reset();
        local_pool_.push_back(obj);
    }
};
```

**bronx 现状**：
```cpp
// BxStackAllocator (stack_pool.h) - 协程栈池 ✅
class BxStackAllocator {
    static thread_local std::vector<StackMem> pool_;
    
    StackMem alloc(size) {
        if (!pool_.empty()) {
            auto mem = pool_.back();
            pool_.pop_back();
            return mem;
        }
        return mmap(...);  // 池空，mmap 新栈
    }
};

// 但没有通用对象池
```

**对比**：

| 维度 | 工业标准 | bronx |
|------|---------|-------|
| 协程栈池 | ✅ | ✅ 已有 |
| 通用对象池 | ✅ | ❌ 无 |
| 网络 buffer 池 | ✅ | ❌ 无 |

**是否需要**：
- 网关场景：HTTP 请求对象可以池化
- **优先级 P2**（优化项，1 周）

---

### 13. 内存池（Memory Pool）

#### 工业实现

**什么是内存池**：
```
预分配大块内存，切成小块复用
避免频繁 malloc/free 的碎片化

与对象池区别：
- 对象池：管理完整对象
- 内存池：管理原始内存块
```

**典型实现**（jemalloc/tcmalloc 思路）：
```cpp
class MemoryPool {
    struct Block {
        void* mem;
        size_t size;
        bool used;
    };
    
    std::vector<Block> blocks_;
    
public:
    void* alloc(size_t size) {
        // 1. 找空闲块（first-fit）
        for (auto& b : blocks_) {
            if (!b.used && b.size >= size) {
                b.used = true;
                return b.mem;
            }
        }
        
        // 2. 池空，从系统分配
        void* mem = malloc(size);
        blocks_.push_back({mem, size, true});
        return mem;
    }
    
    void free(void* ptr) {
        for (auto& b : blocks_) {
            if (b.mem == ptr) {
                b.used = false;
                return;
            }
        }
    }
};
```

**bronx 现状**：
```cpp
// mempool.h (gateway 层预留，未实现)
class MemoryPoolManager {
    // TODO: 实现内存池
};
```

**对比**：

| 维度 | 工业标准 | bronx |
|------|---------|-------|
| 通用内存池 | ✅ tcmalloc/jemalloc | ❌ 无 |
| 协程栈池 | ✅ | ✅ 已有 |
| 自研内存池 | 可选 | ❌ 预留未实现 |

**是否需要**：
- 现代系统 jemalloc/tcmalloc 已够好
- 自研内存池投入产出比低
- **优先级 P3**（可不做）

---

### 14. 插件系统（Plugin Loader）

#### 工业实现

**来源**：[Plugin Architecture](https://www.einfochips.com/blog/a-practical-guide-to-plugin-architecture/)

**什么是插件系统**：
```
运行时动态加载 .so/.dll
扩展功能无需重新编译主程序

典型场景：
- 协议插件（加新协议无需改主程序）
- 中间件插件（动态加载新中间件）
- 编解码插件
```

**简单实现**：
```cpp
class PluginManager {
    std::map<string, void*> handles_;  // 插件句柄
    
public:
    void load(const string& path) {
        void* handle = dlopen(path.c_str(), RTLD_NOW);
        if (!handle) {
            throw runtime_error(dlerror());
        }
        
        // 调用插件初始化函数
        auto init = (InitFunc)dlsym(handle, "plugin_init");
        init();
        
        handles_[path] = handle;
    }
    
    void unload(const string& path) {
        auto it = handles_.find(path);
        if (it != handles_.end()) {
            dlclose(it->second);
            handles_.erase(it);
        }
    }
};
```

**插件接口**：
```cpp
// plugin.h
class IPlugin {
public:
    virtual ~IPlugin() = default;
    virtual void init() = 0;
    virtual void process(Request& req) = 0;
};

// 插件实现
extern "C" IPlugin* plugin_init() {
    return new MyPlugin();
}
```

**bronx 现状**：
```cpp
// 无插件系统
// 中间件是编译期静态链接
```

**对比**：

| 维度 | 工业标准 | bronx |
|------|---------|-------|
| 动态加载 | ✅ dlopen | ❌ 静态编译 |
| 热更新 | ✅ reload .so | ❌ 需重启 |
| 扩展性 | ✅ 加插件 | ⚠️ 改代码 |

**是否需要**：
- 大型框架才需要（如 Nginx modules）
- bronx 网关中间件已够用
- **优先级 P3**（可不做）

---

### 15. 环境变量管理（Env Wrapper）

**已在前面文档分析过，优先级 P0，此处略。**

---

## 三、优先级排序

### P0 - 必须补（1 周内）

| 模块 | 工作量 | 理由 |
|------|--------|------|
| **崩溃处理器** | 1 天 | 生产环境必需，崩溃自动打栈 |
| **命令行解析** | 3 天 | 灵活部署，测试切换参数 |
| **环境变量管理** | 1 天 | 容器化部署标配 |

**共计 5 天**

---

### P1 - 短期补（1 月内）

| 模块 | 工作量 | 理由 |
|------|--------|------|
| **定时器优化** | 3 天 | 海量连接场景，Timer Wheel 性能更好 |
| **配置校验** | 5 天 | 启动时拦截非法配置 |
| **日志文件轮转** | 3 天 | 自动化运维 |

**共计 11 天**

---

### P2 - 可选补（按需）

| 模块 | 工作量 | 理由 |
|------|--------|------|
| **性能分析器** | 2 周 | 性能优化时需要，非前置必需 |
| **对象池** | 1 周 | 优化项，高频对象可池化 |
| **内存池** | 2 周 | tcmalloc 已够好，自研投入产出比低 |

---

### P3 - 不建议做

| 模块 | 理由 |
|------|------|
| **插件系统** | bronx 不是框架平台，中间件已够用 |

---

## 四、各模块对比表

| 模块 | brpc | muduo | Skynet | **bronx** | 优先级 |
|------|------|-------|--------|-----------|--------|
| 配置管理 | ✅ gflags | ❌ | ✅ Lua | ✅ YAML | - |
| 日志系统 | ✅ glog | ✅ 异步 | ✅ | ✅ 异步+限流 | - |
| 线程管理 | ✅ | ✅ | ✅ | ✅ | - |
| 启动框架 | ❌ | ❌ | ✅ | ✅ | - |
| **命令行解析** | ✅ gflags | ❌ | ✅ | ❌ | **P0** |
| **崩溃处理器** | ✅ 内置 | ❌ | ✅ | ⚠️ 网关有 | **P0** |
| **定时器** | ✅ heap | ✅ wheel | ✅ | ✅ 红黑树 | **P1** |
| **环境变量** | ✅ | ❌ | ✅ | ❌ | **P0** |
| 性能分析器 | ✅ /pprof | ❌ | ❌ | ❌ | P2 |
| 对象池 | ✅ | ❌ | ✅ | ⚠️ 栈池有 | P2 |
| 内存池 | ✅ tcmalloc | ❌ | ❌ | ❌ | P3 |
| 插件系统 | ❌ | ❌ | ✅ | ❌ | P3 |

---

## 五、总结

### bronx 前置层现状

**已有且优秀**：
- ✅ 配置管理（热更新机制强）
- ✅ 日志系统（异步+限流独特）
- ✅ 线程/锁/单例（齐全）
- ✅ 启动框架（钩子清晰）

**缺失但重要**：
1. **崩溃处理器**（最高优先级）
2. **命令行解析**（灵活性必需）
3. **环境变量管理**（容器化必需）
4. **定时器优化**（性能优化项）

**可不做**：
- 内存池（tcmalloc 够好）
- 插件系统（非平台型框架）

### 与工业框架差距

**不是"功能少"，是"部分模块待补"**：
- bronx 核心框架（协程/网络/配置/日志）已完整
- 缺的是"外围工具"（命令行/崩溃处理/性能分析）

### 下一步行动

**本周（P0）**：
```bash
# 1. 崩溃处理器
vim src/bronx/env/include/crash_handler.h  # 新建
vim src/bronx/misc/src/app.cpp             # init 里注册

# 2. 命令行解析
vim src/bronx/env/include/cmdline.h        # 新建
vim src/bronx/misc/src/app.cpp             # init 里解析

# 3. 环境变量管理
vim src/bronx/env/include/env.h            # 新建
vim src/bronx/env/src/config.cpp           # LoadFromYaml 后读环境变量
```

**本月（P1）**：
```bash
# 4. 定时器优化（可选）
vim src/bronx/core/include/timer_wheel.h   # 新实现
vim src/bronx/core/include/reactor.h       # 集成

# 5. 配置校验 + 日志轮转（前面已分析）
```

**关键**：先补 P0（崩溃处理/命令行/环境变量），再按需补 P1（定时器/校验/轮转）。
