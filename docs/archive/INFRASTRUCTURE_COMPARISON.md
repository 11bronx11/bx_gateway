# bronx 基础设施层对比分析

## 目的

对比 bronx 的非协程层（配置/日志/监控/运维/生命周期管理等基础设施）与工业框架的差距。

---

## 一、bronx 基础设施现状盘点

### 1. 配置管理 (src/bronx/env/config.h)

**现有能力**：
```cpp
class BxConfig {
    // YAML 驱动的强类型配置
    BxConfigVar<T>::Lookup(name, default, desc);
    LoadFromYaml(root);
    
    // 变更监听器（热更新传导）
    var->addListener([](old, new) { ... });
};
```

**特性**：
- ✅ YAML 配置文件
- ✅ 类型安全（`BxConfigVar<T>`）
- ✅ 变更回调（热更新通知）
- ✅ STL 容器支持（vector/map/set）
- ✅ 读写锁保护

**缺失**：
- ❌ 无配置验证（schema / constraints）
- ❌ 无配置版本控制
- ❌ 无环境变量覆盖
- ❌ 无命令行参数覆盖
- ❌ 无配置中心集成（etcd/Consul）
- ❌ 无配置审计日志

### 2. 日志系统 (src/bronx/env/log.h)

**现有能力**：
```cpp
// 分级日志 + 多 appender
BxLogger::log(event);
BxStdoutLogAppender / BxFileLogAppender

// 格式化
BxLogFormatter (pattern)
BxJsonFormatter (结构化 JSON)

// 异步落盘
BxAsyncLogger (双缓冲 + MPSC 队列)

// 限流
BxLogRateLimiter (令牌桶，防日志风暴)
```

**特性**：
- ✅ 分级日志（DEBUG/INFO/WARN/ERROR/FATAL）
- ✅ 多 appender（控制台/文件）
- ✅ Pattern 格式化
- ✅ **结构化 JSON 输出**（自研）
- ✅ **异步落盘**（双缓冲 + 背压）
- ✅ **令牌桶限流**（防日志风暴）
- ✅ 热更新（监听配置变化）

**缺失**：
- ❌ 无日志轮转（依赖外部 logrotate）
- ❌ 无网络 appender（syslog/fluentd/Loki）
- ❌ 无 trace ID 传播（分布式追踪）
- ❌ 无日志采样策略（除了令牌桶的硬限速）
- ❌ 无日志聚合查询接口

### 3. 监控指标 (src/gateway/metrics.h)

**现有能力**：
```cpp
class GatewayMetrics {
    // 原子计数器（无锁）
    std::atomic<uint64_t> requests, responses, ...;
    
    // 直方图（固定桶）
    std::array<std::atomic<uint64_t>, 12> latBuckets;
    
    // per-route 聚合（mutex 保护）
    std::unordered_map<string, RouteCounters> routeMap;
    
    // JSON 快照
    Snapshot snapshot();
};
```

**特性**：
- ✅ 丰富的业务指标（60+ 指标）
- ✅ 原子计数器（无锁）
- ✅ 直方图（延迟分布）
- ✅ per-route 聚合
- ✅ JSON 导出（`/stats`）

**缺失**：
- ❌ 无 Prometheus 格式导出
- ❌ 无指标推送（pushgateway）
- ❌ 无指标标签（labels/tags）
- ❌ 无动态指标注册
- ❌ 无指标采样（高基数问题）
- ❌ 无 trace 关联

### 4. 健康检查 (src/gateway/admin.h)

**现有能力**：
```cpp
GET /healthz   → "OK"
GET /stats     → JSON metrics
GET /routes    → 路由表
POST /reload   → 热重载
```

**特性**：
- ✅ 简单存活检查（`/healthz`）
- ✅ 指标暴露（`/stats`）
- ✅ 热重载（`/reload`）
- ✅ 独立 admin 口（与业务口分离）

**缺失**：
- ❌ 无就绪检查（readiness）区分
- ❌ 无深度健康检查（数据库/上游连通性）
- ❌ 无启动/停止探针
- ❌ 无健康检查配置（超时/重试）

### 5. 生命周期管理 (src/bronx/misc/app.h)

**现有能力**：
```cpp
class BxApplication {
    bool init(argc, argv);   // 初始化
    int run();               // 运行
    void stop();             // 停机
    void reload();           // 热加载
    
protected:
    virtual bool onInit();
    virtual bool onStart();
    virtual void onStop();
    virtual void onReload();
};
```

**特性**：
- ✅ 信号处理（SIGINT/SIGTERM/SIGHUP）
- ✅ 优雅停机（stop 回调）
- ✅ 热重载（SIGHUP）
- ✅ 钩子机制（init/start/stop/reload）

**缺失**：
- ❌ 无启动超时控制
- ❌ 无停机超时（强制杀）
- ❌ 无依赖注入框架
- ❌ 无启动阶段划分（pre-init/post-init）
- ❌ 无资源清理验证

---

## 二、工业框架基础设施对比

### A. 配置管理

#### 1. brpc - gflags 驱动

**来源**：[brpc docs - gflags](https://brpc.apache.org/docs/client/basics/)

**架构**：
```cpp
// Google gflags: 命令行优先
DEFINE_int32(port, 8080, "server port");
DEFINE_string(conf, "server.conf", "config file");

// 运行时修改（/flags 接口）
GET /flags/port          → 8080
POST /flags/port?setv=9090
```

**特性**：
- ✅ 命令行参数覆盖
- ✅ HTTP 动态修改（`/flags`）
- ✅ 配置文件回退
- ✅ 类型验证
- ✅ 帮助文本自动生成

**与 bronx 对比**：
| 维度 | brpc | bronx |
|------|------|-------|
| 命令行参数 | ✅ gflags | ❌ 无 |
| 运行时修改 | ✅ `/flags` | ❌ 需 reload |
| 验证 | ✅ validator | ❌ 无 |
| 优先级 | 命令行 > 文件 | 仅文件 |

#### 2. Skynet - INI + Lua

**来源**：[cloudwu/skynet](https://github.com/cloudwu/skynet)

**架构**：
```lua
-- skynet 启动配置
config = {
    thread = 8,
    harbor = 0,
    start = "main",
    bootstrap = "snlua bootstrap",
}

-- 运行时配置（服务级）
skynet.getenv("thread")  -- 8
```

**特性**：
- ✅ INI 格式（简单场景）
- ✅ Lua 脚本配置（复杂逻辑）
- ✅ 服务级配置隔离

**与 bronx 对比**：
- bronx YAML 比 Skynet INI 表达力强
- Skynet Lua 脚本可执行逻辑（bronx YAML 纯数据）

#### 3. 生产级配置管理共识

**来源**：[多个生产实践](https://medium.com/@shahharsh172/mastering-observability-in-spring-boot-microservices-a-production-ready-guide-b65717e5663a)

**三层配置优先级**（行业标准）：
```
1. 命令行参数         （最高优先级）
2. 环境变量           （容器化必需）
3. 配置文件           （默认值）
```

**配置中心集成**：
- etcd / Consul（服务发现 + 配置）
- Apollo / Nacos（国内常用）
- K8s ConfigMap / Secret

**bronx 缺失**：
- 无命令行/环境变量覆盖
- 无配置中心集成
- 无配置版本控制

---

### B. 日志系统

#### 1. brpc - glog

**来源**：[Google glog](https://github.com/google/glog)

**架构**：
```cpp
// Google glog
LOG(INFO) << "message";
VLOG(1) << "verbose";

// 特性
- 自动日志轮转（按大小/时间）
- 多级 VLOG（可调试详细度）
- 崩溃时自动 dump 栈
```

**与 bronx 对比**：
| 维度 | glog | bronx |
|------|------|-------|
| 日志轮转 | ✅ 内置 | ❌ 依赖外部 |
| VLOG | ✅ 多级详细度 | ❌ 固定 5 级 |
| 崩溃栈 | ✅ 自动 dump | ❌ 需手动 |
| 网络输出 | ❌ 无 | ❌ 无 |

#### 2. 微服务可观测性三支柱

**来源**：[Observability Stack](https://medium.com/@mustufa589/spring-boot-observability-stack-opentelemetry-prometheus-loki-tempo-grafana-7341dc655f1d)

**行业共识（2026）**：
```
Logs    → Loki / ELK
Metrics → Prometheus
Traces  → Tempo / Jaeger

统一入口：OpenTelemetry
```

**关键能力**：
```cpp
// Trace ID 传播
LOG(INFO) << "[trace_id=" << ctx.trace_id << "] message";

// 结构化日志
{"time":"...", "level":"INFO", "trace_id":"...", "msg":"..."}

// 日志 <-> Trace 关联
点击日志跳转到对应 trace span
```

**bronx 现状**：
- ✅ 结构化 JSON（BxJsonFormatter）
- ❌ 无 trace ID 传播
- ❌ 无日志-trace 关联
- ❌ 无 OpenTelemetry 集成

#### 3. 日志采样策略

**来源**：[Production logging best practices](https://support.tools/go-observability-kubernetes-microservices/)

**高并发场景问题**：
- 每秒 10 万请求 → 10 万条 access log
- 磁盘 IO 爆炸 / 日志成本高

**采样策略**：
```cpp
// 1. 固定采样率（1%）
if (rand() % 100 == 0) log();

// 2. 错误全采 + 成功采样
if (status >= 400 || rand() % 100 == 0) log();

// 3. 令牌桶限速（bronx 已有）
if (rateLimiter.allow()) log();

// 4. 尾部采样（trace 级）
if (trace.hasError() || trace.latency > p95) exportTrace();
```

**bronx 现状**：
- ✅ 令牌桶限速（每秒配额）
- ❌ 无采样率配置
- ❌ 无错误全采 + 成功采样
- ❌ 无 trace 级尾部采样

---

### C. 监控指标

#### 1. Prometheus 格式（行业标准）

**来源**：[Prometheus metrics](https://prometheus.io/docs/concepts/metric_types/)

**四种指标类型**：
```
Counter   - 只增计数器（requests_total）
Gauge     - 瞬时值（active_connections）
Histogram - 分布统计（request_duration_seconds）
Summary   - 分位数（已过时，用 Histogram）
```

**导出格式**：
```
# HELP http_requests_total Total HTTP requests
# TYPE http_requests_total counter
http_requests_total{method="GET",status="200"} 12345

# HELP http_request_duration_seconds Request duration
# TYPE http_request_duration_seconds histogram
http_request_duration_seconds_bucket{le="0.005"} 123
http_request_duration_seconds_bucket{le="0.01"} 456
http_request_duration_seconds_bucket{le="+Inf"} 789
http_request_duration_seconds_sum 12.34
http_request_duration_seconds_count 789
```

**关键特性**：
- **标签（Labels）**：多维度聚合
  ```
  http_requests{method="GET", route="/api/users", status="200"}
  http_requests{method="POST", route="/api/users", status="201"}
  ```
- **自动抓取（Pull）**：Prometheus 定期拉取
- **PromQL 查询**：强大的聚合语言

**bronx 现状**：
| 维度 | Prometheus | bronx |
|------|-----------|-------|
| 格式 | 文本行协议 | JSON |
| 标签 | ✅ 多维度 | ❌ 平铺字段 |
| 类型 | 4 种语义 | ❌ 只有 counter/gauge |
| 抓取 | Pull 模式 | ❌ 需主动读 |
| 查询 | PromQL | ❌ 无 |

#### 2. OpenTelemetry Metrics

**来源**：[OpenTelemetry](https://opentelemetry.io/docs/concepts/signals/metrics/)

**统一 SDK**：
```cpp
// OpenTelemetry C++ SDK
auto meter = provider->GetMeter("my-service");
auto counter = meter->CreateCounter("requests");
counter->Add(1, {{"method", "GET"}, {"status", "200"}});
```

**特性**：
- 标准化指标语义
- 多后端导出（Prometheus/Grafana/Datadog）
- 自动追踪关联

**bronx 缺失**：
- 无 OpenTelemetry 集成
- 无标准化指标语义

#### 3. 高基数问题

**来源**：[Prometheus best practices](https://prometheus.io/docs/practices/naming/)

**反模式**：
```cpp
// ❌ 错误：用户 ID 做标签（百万级基数）
http_requests{user_id="123456"}

// ✅ 正确：聚合维度（低基数）
http_requests{route="/api/users", method="GET"}
```

**bronx 现状**：
- ✅ per-route 聚合（低基数）
- ✅ 无 per-user 指标（避开高基数）
- ⚠️ 但因无标签系统，扩展性受限

---

### D. 健康检查

#### 1. Kubernetes 探针标准

**来源**：[K8s health checks](https://kubernetes.io/docs/tasks/configure-pod-container/configure-liveness-readiness-startup-probes/)

**三种探针**：
```yaml
# 存活探针（进程活着？）
livenessProbe:
  httpGet:
    path: /healthz
    port: 9090
  initialDelaySeconds: 5
  periodSeconds: 10

# 就绪探针（能接流量？）
readinessProbe:
  httpGet:
    path: /ready
    port: 9090
  initialDelaySeconds: 5
  periodSeconds: 5

# 启动探针（启动完成？）
startupProbe:
  httpGet:
    path: /started
    port: 9090
  failureThreshold: 30
  periodSeconds: 10
```

**语义区分**：
| 探针 | 失败行为 | 用途 |
|------|---------|------|
| liveness | 重启 Pod | 检测死锁/挂起 |
| readiness | 摘除流量 | 检测临时不可用 |
| startup | 等待启动 | 慢启动服务 |

**深度健康检查**：
```go
// 检查依赖
func ready() bool {
    return db.Ping() && redis.Ping() && upstream.Ping()
}
```

**bronx 现状**：
| 维度 | K8s 标准 | bronx |
|------|---------|-------|
| 存活 | `/healthz` | ✅ `/healthz` |
| 就绪 | `/ready` | ❌ 无 |
| 启动 | `/started` | ❌ 无 |
| 深度检查 | ✅ 检查依赖 | ❌ 只返回 "OK" |

#### 2. 优雅停机

**来源**：[Graceful shutdown guide](https://thelinuxcode.com/graceful-shutdown-in-distributed-systems-and-microservices-a-practical-field-guide/)

**标准流程**：
```
1. 收到 SIGTERM
2. 停止接受新连接（accept）
3. 等待已有连接处理完（drain）
   - 设置超时（30s）
   - 过期强制关闭
4. 关闭资源（数据库/缓存连接）
5. 退出进程
```

**K8s 滚动更新场景**：
```
Pod 收到 SIGTERM
  ↓
同时：
  - Pod 状态变 Terminating
  - 从 Service Endpoints 摘除
  ↓
等待 Service 摘除生效（通常 2-5s）
  ↓
开始 drain 连接（grace period 30s）
  ↓
超时强杀（SIGKILL）
```

**bronx 现状**：
- ✅ `BxTcpServer::stop()` 停止 accept
- ✅ `drain()` 等待连接处理完
- ❌ 无停机超时配置
- ❌ 无摘除前等待（K8s 场景）
- ❌ 无就绪探针配合

---

### E. 分布式追踪

#### 1. OpenTelemetry Tracing

**来源**：[OpenTelemetry tracing](https://opentelemetry.io/docs/concepts/signals/traces/)

**核心概念**：
```
Trace（调用链）
  └─ Span（单个操作）
      ├─ trace_id（全局唯一）
      ├─ span_id（span 唯一）
      ├─ parent_span_id（父 span）
      ├─ attributes（标签）
      └─ events（事件）
```

**传播**：
```
Client (Span A)
  → HTTP Header: traceparent: 00-trace_id-span_id-01
  → Server (Span B, parent=A)
    → Upstream (Span C, parent=B)
```

**可观测性链条**：
```
请求失败
  ↓
查看日志（有 trace_id）
  ↓
点击跳转到 trace
  ↓
看到完整调用链
  ↓
定位慢查询/超时服务
```

**bronx 现状**：
- ❌ 无 trace ID 生成
- ❌ 无 trace 传播
- ❌ 无 span 记录
- ❌ 无 OpenTelemetry 集成

#### 2. 网关追踪特殊性

**来源**：生产实践

**场景**：
```
外部请求（无 trace_id）
  → 网关生成 trace_id
  → 透传给上游（注入 header）
  → 上游继续传播
```

**实现**：
```cpp
// 网关中间件
if (!req.hasHeader("traceparent")) {
    string trace_id = generateTraceId();
    req.addHeader("traceparent", formatW3C(trace_id));
    ctx.setTraceId(trace_id);
}

// 透传给上游
proxyReq.addHeader("traceparent", req.header("traceparent"));

// 写日志时关联
LOG(INFO) << "[trace_id=" << ctx.traceId() << "] " << msg;
```

**bronx 缺失**：
- 无 trace ID 生成与传播
- 日志无 trace ID 字段

---

## 三、关键差距总结

### 差距 1：配置管理（中等差距）

| 维度 | bronx | 工业标准 | 差距 |
|------|-------|---------|------|
| 配置源 | YAML 文件 | 命令行 + 环境变量 + 文件 | **2 层缺失** |
| 运行时修改 | 需 reload | HTTP 接口直接改 | **用户体验差** |
| 验证 | 无 | Schema / Constraints | **易误配** |
| 配置中心 | 无 | etcd/Consul 集成 | **分布式短板** |

**影响**：
- 容器化部署不友好（无环境变量覆盖）
- 微服务场景缺配置中心
- 配置错误只能运行时发现

### 差距 2：可观测性（大差距）

| 维度 | bronx | 工业标准 | 差距 |
|------|-------|---------|------|
| 日志格式 | JSON ✅ | JSON + Trace ID | **无关联** |
| 指标格式 | JSON | Prometheus 文本 | **不兼容** |
| 追踪 | 无 | OpenTelemetry | **全缺失** |
| 统一 SDK | 无 | OpenTelemetry | **各自为政** |

**影响**：
- Prometheus 抓不了（需转换）
- 无法追踪请求链路
- 日志/指标/追踪割裂
- 故障排查困难

### 差距 3：健康检查（小差距）

| 维度 | bronx | 工业标准 | 差距 |
|------|-------|---------|------|
| 存活探针 | ✅ `/healthz` | `/healthz` | 无 |
| 就绪探针 | ❌ 无 | `/ready` | **K8s 需要** |
| 深度检查 | ❌ 只返回 OK | 检查依赖 | **不可靠** |

**影响**：
- K8s 滚动更新可能丢流量
- 无法区分"挂了"vs"临时不可用"

### 差距 4：优雅停机（小差距）

| 维度 | bronx | 工业标准 | 差距 |
|------|-------|---------|------|
| drain 连接 | ✅ 有 | 有 | 无 |
| 停机超时 | ❌ 无 | 30s 超时 + 强杀 | **可能卡死** |
| 摘除等待 | ❌ 无 | 等待 Endpoints 更新 | **K8s 场景丢流量** |

**影响**：
- 停机可能卡住（无超时）
- K8s 滚动更新丢流量（未等摘除）

### 差距 5：追踪系统（大差距）

| 维度 | bronx | 工业标准 | 差距 |
|------|-------|---------|------|
| Trace ID | ❌ 无 | OpenTelemetry | **全无** |
| Span 记录 | ❌ 无 | 自动埋点 | **全无** |
| 日志关联 | ❌ 无 | trace_id 字段 | **无法关联** |

**影响**：
- 无法追踪请求全链路
- 日志无法定位到请求
- 故障排查盲目

---

## 四、优先级排序（ROI 分析）

### P0 - 立即补（Kubernetes 部署必需）

#### 1. 就绪探针 `/ready`（1 天）

**为什么必须**：
- K8s 滚动更新时区分"挂了"vs"临时不可用"
- 无就绪探针会导致流量打到未准备好的 Pod

**实现**：
```cpp
// admin.cpp
GET /ready → {
    if (!m_gw->isAccepting()) return 503;  // 停机中
    if (m_gw->getActiveConns() > maxConns) return 503;  // 过载
    // TODO: 检查上游连通性
    return 200;
}
```

#### 2. 环境变量覆盖配置（2 天）

**为什么必须**：
- 容器化部署标配（12-factor app）
- K8s ConfigMap/Secret 依赖环境变量

**实现**：
```cpp
// config.cpp LoadFromYaml 后
for (auto& var : GetDatas()) {
    string envKey = "BRONX_" + toUpper(var.first);
    if (const char* val = getenv(envKey.c_str())) {
        var.second->fromString(val);  // 环境变量覆盖
    }
}
```

#### 3. 停机超时 + 强杀（1 天）

**为什么必须**：
- 防止停机卡死
- K8s 有 grace period（默认 30s）

**实现**：
```cpp
// app.cpp
void BxApplication::stop() {
    onStopBegin();
    
    // 等待 drain，最多 28s（留 2s 给 onStopEnd）
    auto deadline = steady_clock::now() + 28s;
    while (m_gw->getActiveConns() > 0) {
        if (steady_clock::now() > deadline) {
            LOG(WARN) << "Stop timeout, force close " 
                      << m_gw->getActiveConns() << " conns";
            m_gw->closeAllConnections();
            break;
        }
        sleep_for(100ms);
    }
    
    onStopEnd();
}
```

### P1 - 短期补（可观测性基线）

#### 4. Prometheus 指标导出（3 天）

**为什么重要**：
- Prometheus 是监控标配
- 当前 JSON 格式 Prometheus 抓不了

**实现**：
```cpp
// admin.cpp
GET /metrics → {
    auto snap = GatewayMetrics::instance().snapshot();
    
    ostringstream os;
    os << "# TYPE http_requests_total counter\n";
    os << "http_requests_total " << snap.requests << "\n";
    
    os << "# TYPE http_request_duration_seconds histogram\n";
    for (size_t i = 0; i < snap.reqTime.size(); ++i) {
        os << "http_request_duration_seconds_bucket{le=\""
           << kBucketBounds[i] / 1000.0 << "\"} "
           << snap.reqTime[i] << "\n";
    }
    
    return os.str();
}
```

#### 5. Trace ID 生成与传播（5 天）

**为什么重要**：
- 日志-trace 关联的前提
- 分布式追踪基础

**实现**：
```cpp
// ctx.h
class GatewayContext {
    string trace_id_;  // 新增
public:
    const string& traceId() const { return trace_id_; }
    void setTraceId(string id) { trace_id_ = move(id); }
};

// middlewares/request_id.cpp（改名 trace_id）
string generateTraceId() {
    // W3C Trace Context 格式
    // version-trace_id-parent_id-flags
    // 00-32hex-16hex-01
    return "00-" + randomHex(32) + "-" + randomHex(16) + "-01";
}

void TraceIdMiddleware::handle(Context& ctx, Next next) {
    if (auto tp = ctx.req().header("traceparent")) {
        ctx.setTraceId(parseW3C(tp));
    } else {
        ctx.setTraceId(generateTraceId());
        ctx.req().addHeader("traceparent", ctx.traceId());
    }
    next(ctx);
}

// 透传给上游
proxyReq.addHeader("traceparent", ctx.traceId());

// 日志关联
LOG(INFO) << "[trace_id=" << ctx.traceId() << "] " << msg;
```

#### 6. 结构化日志加 trace_id 字段（1 天）

**实现**：
```cpp
// log.h BxLogEvent
class BxLogEvent {
    string trace_id_;  // 新增
public:
    void setTraceId(string id) { trace_id_ = move(id); }
    const string& getTraceId() const { return trace_id_; }
};

// BxJsonFormatter
{"time":"...", "level":"INFO", "trace_id":"abc123", "msg":"..."}
```

### P2 - 中期补（完整可观测性）

#### 7. OpenTelemetry 集成（2 周）

**收益**：
- 统一日志/指标/追踪
- 自动埋点
- 多后端导出

**依赖**：
```cmake
find_package(opentelemetry-cpp REQUIRED)
```

#### 8. 深度健康检查（3 天）

**实现**：
```cpp
GET /ready → {
    // 检查上游连通性
    for (auto& group : m_gw->upstreamGroups()) {
        if (group->healthyCount() == 0) return 503;
    }
    
    // 检查 ipban daemon
    if (!m_gw->ipbanConnected()) return 503;
    
    return 200;
}
```

#### 9. 配置验证 schema（1 周）

**实现**：
```cpp
// config_schema.h
struct ServerSchema {
    int port;           // required, 1-65535
    string address;     // required, valid IP
    int workers;        // default 4, range [1, 128]
};

// 验证
bool validate(const YAML::Node& node, const Schema& schema);
```

### P3 - 长期探索

#### 10. 配置中心集成（etcd/Consul）

**时机**：微服务化时

#### 11. 日志网络 appender（Loki/Fluentd）

**时机**：日志量大时（> 1GB/天）

---

## 五、工业框架基础设施模式提炼

### 模式 1：三层配置优先级

**所有生产框架共识**：
```
命令行参数（最高） > 环境变量 > 配置文件（默认）
```

**实现**：
```cpp
ConfigValue get(string key) {
    if (cli.has(key)) return cli.get(key);         // 命令行
    if (env.has(key)) return env.get(key);         // 环境变量
    return config.get(key);                         // 文件
}
```

### 模式 2：健康检查三探针

**K8s 标准**：
```
/healthz  → liveness  (挂了？重启)
/ready    → readiness (能接流量？摘除)
/started  → startup   (启动完成？等待)
```

### 模式 3：可观测性三支柱

**统一 SDK（OpenTelemetry）**：
```cpp
// 一次埋点，三种信号
auto span = tracer->StartSpan("handle_request");
span->SetAttribute("http.method", "GET");

LOG(INFO) << "Processing request";  // 自动带 trace_id

metrics->RecordLatency(duration);   // 自动带 span 属性
```

### 模式 4：优雅停机标准流程

```
1. 收到信号（SIGTERM）
2. 标记 shutting down（就绪探针返回 503）
3. 等待负载均衡器摘除（2-5s）
4. 停止接受新连接
5. drain 已有连接（超时 30s）
6. 超时强杀未完成连接
7. 清理资源
8. 退出
```

### 模式 5：指标标签化

**Prometheus 范式**：
```cpp
// ❌ 错误：每个维度一个指标
atomic<uint64_t> requests_get_200;
atomic<uint64_t> requests_post_200;
atomic<uint64_t> requests_get_404;
// ...（指数爆炸）

// ✅ 正确：一个指标 + 标签
http_requests_total{method="GET", status="200"}
http_requests_total{method="POST", status="200"}
http_requests_total{method="GET", status="404"}
```

---

## 六、bronx 补强路线图

### Phase 1：K8s 就绪（1 周）

```
Day 1-2: 就绪探针 + 环境变量覆盖
Day 3-4: 停机超时 + 强杀
Day 5:   K8s 部署验证
```

**产出**：bronx 可在 K8s 滚动更新时零丢流量。

### Phase 2：可观测性基线（2 周）

```
Week 1: Prometheus 指标导出 + Trace ID 传播
Week 2: 日志关联 + Grafana 仪表盘
```

**产出**：标准监控栈（Prometheus + Grafana + Loki）。

### Phase 3：深度可观测性（1 月）

```
Week 1-2: OpenTelemetry 集成
Week 3:   Span 埋点（网关关键路径）
Week 4:   端到端追踪验证
```

**产出**：完整追踪链路（网关 → 上游 → 数据库）。

### Phase 4：配置增强（1 月）

```
Week 1: Schema 验证
Week 2: 配置中心集成（etcd）
Week 3-4: 动态配置更新（无需 reload）
```

**产出**：微服务级配置管理。

---

## 七、总结

### bronx 基础设施评分

| 维度 | 评分 | 对比工业标准 |
|------|------|-------------|
| 配置管理 | ⭐⭐⭐ | 缺命令行/环境变量/配置中心 |
| 日志系统 | ⭐⭐⭐⭐ | 有异步/限流/JSON，缺 trace 关联 |
| 监控指标 | ⭐⭐⭐ | 有业务指标，缺 Prometheus 格式 |
| 健康检查 | ⭐⭐ | 缺就绪探针/深度检查 |
| 生命周期 | ⭐⭐⭐ | 有优雅停机，缺超时控制 |
| 分布式追踪 | ⭐ | 全缺失 |
| **整体** | ⭐⭐⭐ | 基础可用，缺现代可观测性 |

### 核心短板

1. **无分布式追踪**（最大差距）
   - 无法追踪请求链路
   - 故障排查盲目

2. **Prometheus 不兼容**（可观测性）
   - 需转换才能用
   - 无标签系统

3. **K8s 集成不完整**（云原生）
   - 缺就绪探针
   - 停机可能丢流量

### 核心优势

1. **异步日志**（生产级）
   - 双缓冲 + 背压
   - 性能优秀

2. **令牌桶限流**（自研）
   - 防日志风暴
   - 工业框架少见

3. **结构化 JSON**（自研）
   - 下游直接摄取
   - 无需解析

### 下一步行动

**今天**：
```bash
# 1. 加就绪探针
vim src/gateway/src/admin.cpp  # 添加 /ready

# 2. 环境变量覆盖
vim src/bronx/env/src/config.cpp  # LoadFromYaml 后读环境变量
```

**本周**：
```bash
# 3. 停机超时
vim src/bronx/misc/src/app.cpp  # stop() 加超时

# 4. Prometheus 指标
vim src/gateway/src/admin.cpp  # /metrics 文本格式
```

**本月**：
```bash
# 5. Trace ID 传播
vim src/gateway/include/ctx.h  # 加 trace_id_ 字段
vim src/gateway/middlewares/trace_id.cpp  # 生成与传播

# 6. 日志关联
vim src/bronx/env/include/log.h  # BxLogEvent 加 trace_id_
```

**关键**：先补 K8s 就绪（P0），再补可观测性（P1），最后补配置中心（P2）。
