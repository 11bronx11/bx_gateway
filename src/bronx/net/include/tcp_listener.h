#pragma once

#include <memory>
#include <functional>
#include <vector>
#include <string>
#include <unordered_map>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <exception>
#include "net_socket.h"
#include "reactor.h"
#include "endpoint.h"
#include "sync.h"
#include "noncopyable.h"


namespace bronx{

// BxTcpServer 运行状态
struct TcpServerStats {
    size_t   activeConnections = 0;   // 当前活跃连接数
    uint64_t acceptedTotal     = 0;   // 累计 accept 成功数
    uint64_t closedTotal       = 0;   // 累计连接关闭(onConnection 返回)数
    uint64_t acceptErrors      = 0;   // 累计 accept 失败数
    uint64_t rejectedTotal     = 0;   // Connections refused by the admission gate.
    bool     stopping          = false;
    bool     draining          = false;
};

// BxTcpServer 资源/超时选项
struct TcpServerOptions {
    size_t   maxConnections      = 10000;   // 最大并发连接数,超过则 accept 后立即关闭
    uint64_t drainTimeoutMs      = 30000;   // drain 后强制关闭剩余连接的超时
    uint64_t acceptErrorBackoffMs = 10;     // accept 连续失败时的退避(防 EMFILE 空转刷屏)
};

struct TcpConnectionInfo {
    uint64_t id;
    BxSocket::weak_ptr socket;
};

class BxTcpServer: public std::enable_shared_from_this<BxTcpServer>, public Noncopyable {
public:
    using ptr = std::shared_ptr<BxTcpServer>;

    BxTcpServer(BxIoManager* ioworker = BxIoManager::Current(),
              BxIoManager* acceptWorker = BxIoManager::Current());
    virtual ~BxTcpServer();

    // 绑定地址，返回绑定是否成功
    virtual bool bind(BxAddress::ptr addr);

    // 绑定一组地址，只有全部bind成功才返回true
    // fail: 存放绑定失败的地址
    virtual bool bind(const std::vector<BxAddress::ptr>& addrs, std::vector<BxAddress::ptr>& fails);

    // 启动服务(得先 bind 成功),把每个监听 socket 的 acceptLoop 投到 acceptWorker。
    // 已经在跑就直接返回 true(幂等)。主链起点。
    virtual bool start();

    // 停止服务:停止监听 + 关闭监听 socket + 关闭所有活跃连接
    virtual void stop();

    // Stop admission and cancel socket waits immediately, then waitDrain joins
    // handlers and lifecycle hooks. This does not interrupt executing CPU code.
    // timeout_ms=0 uses options.drainTimeoutMs.
    virtual void drain(uint64_t timeout_ms = 0);

    // Management thread only; includes accept-loop exit. Timeout is not a kill.
    bool waitDrain(uint64_t timeout_ms = 0);

    // 是否正在排干
    bool isDraining() const { return draining_.load(); }

    // 当前活跃连接数
    size_t getActiveConnectionCount() const { return activeConn_.load(); }

    // 运行状态快照
    TcpServerStats getStats() const;
    std::vector<TcpConnectionInfo> getConnections() const;

    // 选项读写
    TcpServerOptions getOptions() const { std::lock_guard lock(connMutex_); return options_; }
    void setOptions(const TcpServerOptions& v) { std::lock_guard lock(connMutex_); options_ = v; }

    // Configure name/receive timeout before start; options and stats are snapshots.
    uint64_t getRecvTimeout() const { return recvTimeout_; }
    void setRecvTimeout(uint64_t v) { recvTimeout_ = v; }

    // 获取/设置服务器名称
    std::string getName() const { return name_; }
    void setName(const std::string& v) { name_ = v; }

    // 是否停止
    bool isStop() const { return isStop_; }

    // 获取监听Socket
    std::vector<BxSocket::ptr> getSocks() const;

protected:
    // accept 循环,跑在 acceptWorker 的协程里:accept 出客户端 → 限流/draining 检查
    // → 登记连接表+计数 → 把 serveConnection 投到 ioworker。accept 失败按 errno 退避或退出。
    virtual void acceptLoop(BxSocket::ptr sock);

    // 处理单条客户端连接,业务入口,子类重写(基类只打印一下)。
    // 一般是拿 BxSocketStream 包一层 client 再收发,函数返回就代表这条连接处理完了。
    virtual void onConnection(BxSocket::ptr client);

    // Ordered per connection, on its serving Fiber, outside the registry lock.
    // The close hook runs after socket close, before registry removal. Hooks may
    // query the registry or yield; waitDrain includes them. Exceptions cannot
    // skip cleanup. An open/handler exception is passed to the close hook.
    virtual void onConnectionOpen(uint64_t id, BxSocket::ptr client) {}
    virtual void onConnectionClose(uint64_t id, BxSocket::ptr client,
                                   std::exception_ptr error) {}

    // 连接表操作(并发安全)
    uint64_t nextConnectionId() { return nextConnId_.fetch_add(1); }
    bool addConnection(uint64_t id, BxSocket::ptr conn);
    void removeConnection(uint64_t id);
    // 关闭所有活跃连接(经各自 owner BxIoManager 路由 abortAll+close)
    void closeAllConnections();

private:
    // onConnection 的包装:执行业务 + 结束后从连接表注销 + 计数维护
    void serveConnection(BxSocket::ptr client, uint64_t id);
    void acceptFinished();

private:
    std::vector<BxSocket::ptr> takeListenSockets();
    void closeListenSockets();

private:
    // 监听Socket数组
    std::vector<BxSocket::ptr> socks_;
    mutable std::mutex socksMutex_;
    // 负责对新连接的Socket进行处理的调度器（调度器可作为线程池使用）
    BxIoManager* ioworker_;
    // 负责Socket接收连接的调度器（调度start与stop相关操作）
    BxIoManager* acceptWorker_;
    // 接收超时时间（ms），连接超时或客户端长时间未通信后断开连接
    uint64_t recvTimeout_;
    // 服务器名称
    std::string name_;

    // 服务器是否停止。atomic:stop() 与 acceptLoop(不同线程)并发读写。
    std::atomic<bool> isStop_;

    // --- 连接追踪(阶段3) ---
    // Registry, admission gate and drain predicate share connMutex_.
    mutable std::mutex connMutex_;
    std::unordered_map<uint64_t, std::weak_ptr<BxSocket>> connections_;
    std::atomic<uint64_t> nextConnId_{1};
    std::atomic<size_t>   activeConn_{0};
    std::atomic<bool>     draining_{false};
    size_t acceptLoops_ = 0;
    std::condition_variable drainCv_;
    BxTimer::ptr          drainTimer_;
    // 统计计数
    std::atomic<uint64_t> acceptedTotal_{0};
    std::atomic<uint64_t> closedTotal_{0};
    std::atomic<uint64_t> acceptErrors_{0};
    std::atomic<uint64_t> rejectedTotal_{0};
    // 选项
    TcpServerOptions options_;

protected:
    // 服务器类型
    std::string type_ = "tcp";
};


}
