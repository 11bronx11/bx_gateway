#include "tcp_listener.h"
#include "log.h"
#include "config.h"
#include <chrono>
#include <unistd.h>


static bronx::BxLogger::ptr g_logger = BRONX_LOG_NAME("system");


// 配置项：服务器超时时间，默认2min
static bronx::BxConfigVar<uint64_t>::ptr g_tcp_server_recv_timeout =
    bronx::BxConfig::Lookup("tcp_server.recv_timeout", (uint64_t)(60 * 1000 * 2),
            "tcp server recv timeout");


namespace bronx{


// 构造函数
BxTcpServer::BxTcpServer(BxIoManager* ioworker, BxIoManager* acceptWorker)
    : ioworker_(ioworker)
    , acceptWorker_(acceptWorker)
    , recvTimeout_(g_tcp_server_recv_timeout->getValue())
    , name_("bronx/1.0.0")
    , isStop_(true){
}

// 析构函数
BxTcpServer::~BxTcpServer(){
    closeListenSockets();
}

// 绑定地址，返回绑定是否成功
bool BxTcpServer::bind(BxAddress::ptr addr){
    // 创建一个TCP socket
    BxSocket::ptr sock = BxSocket::MakeTcp(addr);

    // 将地址绑定到创建的TCP socket上
    if(!sock->bind(addr)){
        BRONX_LOG_ERROR(g_logger) << "bind fail errno="
            << errno << " errstr=" << strerror(errno)
            << " addr=[" << addr->toString() << "]";
        return false;
    }

    // 对bind完的socket创建监听
    if(!sock->listen()){
        BRONX_LOG_ERROR(g_logger) << "listen fail errno="
            << errno << " errstr=" << strerror(errno)
            << " addr=[" << addr->toString() << "]";
        return false;
    }

    // bind成功加入m_socks，并日志socket信息
    {
        std::lock_guard<std::mutex> lock(socksMutex_);
        socks_.push_back(sock);
    }
    BRONX_LOG_INFO(g_logger) << "type=" << type_
        << " name=" << name_
        << " server bind success: " << *sock;

    return true;
}

// 绑定一组地址，只有全部bind成功才返回true
// fail: 存放绑定失败的地址
bool BxTcpServer::bind(const std::vector<BxAddress::ptr>& addrs, std::vector<BxAddress::ptr>& fails){
    for(auto& addr : addrs){
        if(!bind(addr)){
            fails.push_back(addr);
        }
    }

    if(!fails.empty()){
        closeListenSockets();
        // 只有全部bind成功才返回true
        return false;
    }

    return true;
}

// 启动服务（需要bind成功后才能执行）
bool BxTcpServer::start(){
    auto self = shared_from_this();
    auto socks = getSocks();
    {
        std::lock_guard lock(connMutex_);
        if (!isStop_ && !draining_) return true;
        if (!ioworker_ || !acceptWorker_ || socks.empty() || activeConn_ || acceptLoops_)
            return false;
        isStop_ = false;
        draining_ = false;
        acceptLoops_ = socks.size();
    }
    bool started = true;
    for(auto& sock : socks){
        if (!acceptWorker_->post([self, sock] {
            struct Guard {
                BxTcpServer* server;
                ~Guard() { server->acceptFinished(); }
            } guard{self.get()};
            self->acceptLoop(sock);
        })) {
            acceptFinished();
            started = false;
        }
    }
    if (!started) stop();
    return started;
}

void BxTcpServer::acceptFinished() {
    std::lock_guard lock(connMutex_);
    --acceptLoops_;
    drainCv_.notify_all();
}

// 停止服务:停止监听 + 关闭监听 socket + 关闭所有活跃连接
void BxTcpServer::stop(){
    {
        std::lock_guard lock(connMutex_);
        isStop_ = true;
    }
    closeListenSockets();
    // 关闭所有已 accept 的活跃连接(偿还"stop 踢不掉长连接"的架构债)
    closeAllConnections();
}

// 优雅排干:停止接新 + 立即踢空闲连接 + 超时兜底强关
void BxTcpServer::drain(uint64_t timeout_ms){
    {
        std::lock_guard lock(connMutex_);
        if (draining_.exchange(true)) return;
        if (!timeout_ms) timeout_ms = options_.drainTimeoutMs;
    }
    BRONX_LOG_INFO(g_logger) << "BxTcpServer draining, timeout=" << timeout_ms
        << "ms active=" << activeConn_.load();

    // 1.停止接收新连接:关闭监听socket(accept协程会因 abortAll 醒来退出)
    auto self = shared_from_this();
    closeListenSockets();

    // 2.立即踢掉所有连接:空闲 keep-alive 阻塞在 recv 等下一请求,不踢就得等
    //   idleTimeoutMs(120s)才超时,远超典型 SIGTERM 等待窗口。
    //   对正在处理请求的连接,close 触发 ECANCELED,协程检测写失败后自然退出,
    //   activeConn_ 计数随即归零。
    if(closeOnDrain()) closeAllConnections();

    if(activeConn_.load() == 0){
        return;
    }

    // 3.超时兜底:极端情况(协程卡住未退出)再强关一次
    auto timer = acceptWorker_->addTimer(timeout_ms, [this, self](){
        size_t remain = activeConn_.load();
        if(remain > 0){
            BRONX_LOG_INFO(g_logger) << "drain timeout, force closing "
                << remain << " connections";
            closeAllConnections();
        }
    }, false);

    bool cancel = false;
    {
        std::lock_guard<std::mutex> lock(connMutex_);
        if(activeConn_.load() == 0){
            cancel = true;
        } else {
            drainTimer_ = timer;
        }
    }
    if(cancel){
        timer->cancel();
    }
}

std::vector<BxSocket::ptr> BxTcpServer::takeListenSockets(){
    std::lock_guard<std::mutex> lock(socksMutex_);
    std::vector<BxSocket::ptr> socks;
    socks.swap(socks_);
    return socks;
}

void BxTcpServer::closeListenSockets(){
    for(auto& sock : takeListenSockets()){
        sock->close();
    }
}

std::vector<BxSocket::ptr> BxTcpServer::getSocks() const {
    std::lock_guard<std::mutex> lock(socksMutex_);
    return socks_;
}

bool BxTcpServer::waitDrain(uint64_t timeout_ms){
    auto current = BxScheduler::Current();
    if (current && (current == ioworker_ || current == acceptWorker_))
        throw std::logic_error("waitDrain must run outside the server schedulers");
    if(timeout_ms == 0){
        timeout_ms = getOptions().drainTimeoutMs;
    }
    auto done = [this](){
        return activeConn_.load() == 0 && acceptLoops_ == 0;
    };
    std::unique_lock<std::mutex> lock(connMutex_);
    if(drainCv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), done)){
        auto timer = std::move(drainTimer_);
        lock.unlock();
        if(timer) timer->cancel();
        return true;
    }
    lock.unlock();
    closeAllConnections();
    lock.lock();
    bool ok = drainCv_.wait_for(lock, std::chrono::milliseconds(500), done);
    auto timer = ok ? std::move(drainTimer_) : nullptr;
    lock.unlock();
    if(timer) timer->cancel();
    return ok;
}

// 连接表:登记
bool BxTcpServer::addConnection(uint64_t id, BxSocket::ptr conn){
    std::lock_guard lock(connMutex_);
    if (isStop_ || draining_ || activeConn_ >= options_.maxConnections) {
        ++rejectedTotal_;
        return false;
    }
    if (!connections_.emplace(id, conn).second) return false;
    ++activeConn_;
    return true;
}

// 连接表:注销
void BxTcpServer::removeConnection(uint64_t id){
    BxTimer::ptr timer;
    {
        std::lock_guard lock(connMutex_);
        if (!connections_.erase(id)) return;
        if (--activeConn_ == 0) timer = std::move(drainTimer_);
        ++closedTotal_;
        drainCv_.notify_all();
    }
    if (timer) timer->cancel();
}

std::vector<TcpConnectionInfo> BxTcpServer::getConnections() const {
    std::lock_guard lock(connMutex_);
    std::vector<TcpConnectionInfo> result;
    result.reserve(connections_.size());
    for (const auto& [id, socket] : connections_) result.push_back({id, socket});
    return result;
}

// 关闭所有活跃连接。BxSocket::close 内部经 owner BxIoManager 路由 abortAll(阶段2 C4),
// 唤醒阻塞在该连接上的 onConnection 协程,使其返回并自然注销。close 幂等,无 double-close。
void BxTcpServer::closeAllConnections(){
    std::vector<BxSocket::ptr> conns;
    {
        std::lock_guard lock(connMutex_);
        conns.reserve(connections_.size());
        for(auto& kv : connections_){
            if(auto s = kv.second.lock()){
                conns.push_back(s);
            }
        }
    }
    for(auto& s : conns){
        s->close();
    }
}

// 运行状态快照
TcpServerStats BxTcpServer::getStats() const {
    std::lock_guard lock(connMutex_);
    TcpServerStats st;
    st.activeConnections = activeConn_.load();
    st.acceptedTotal     = acceptedTotal_.load();
    st.closedTotal       = closedTotal_.load();
    st.acceptErrors      = acceptErrors_.load();
    st.rejectedTotal     = rejectedTotal_.load();
    st.stopping          = isStop_;
    st.draining          = draining_.load();
    return st;
}

// 开始接受连接（对listen中的socket进行accept操作）
void BxTcpServer::acceptLoop(BxSocket::ptr sock){
    // server未停止时持续接收连接
    while(!isStop_ && !draining_){
        // accept接收连接(走 hook do_io,无连接时协程让出)
        BxSocket::ptr client = sock->accept();
        if(client){
            acceptedTotal_.fetch_add(1);

            client->setRecvTimeout(recvTimeout_);
            uint64_t id = nextConnectionId();
            if (!addConnection(id, client)) {
                client->close();
                continue;
            }
            if (!ioworker_->post(std::bind(&BxTcpServer::serveConnection,
                        shared_from_this(), client, id))) {
                client->close();
                removeConnection(id);
            }
        } else {
            const int error = GetFiberErrno();
            // accept失败:轻量退避,防止 EMFILE/ENFILE 等持续失败时空转刷屏
            acceptErrors_.fetch_add(1);
            if(isStop_ || draining_.load() || error == ECANCELED || error == EBADF){
                break;
            }
            if(!isStop_){
                const auto options = getOptions();
                BRONX_LOG_ERROR(g_logger) << "accept errno=" << error
                    << " errstr=" << strerror(error)
                    << " (backoff " << options.acceptErrorBackoffMs << "ms)";
                if(options.acceptErrorBackoffMs > 0){
                    // sleep 走 hook:协程让出,不阻塞线程
                    usleep(options.acceptErrorBackoffMs * 1000);
                }
            }
        }
    }
}

// onConnection 包装:执行业务 + 结束后注销 + 计数维护
void BxTcpServer::serveConnection(BxSocket::ptr client, uint64_t id){
    std::exception_ptr error;
    try {
        onConnectionOpen(id, client);
        onConnection(client);
    } catch (...) {
        error = std::current_exception();
    }
    client->close();
    try {
        onConnectionClose(id, client, error);
    } catch (...) {
        if (!error) error = std::current_exception();
    }
    removeConnection(id);
    if (error) std::rethrow_exception(error);
}

// 处理新连接的Socket
void BxTcpServer::onConnection(BxSocket::ptr client){
    BRONX_LOG_INFO(g_logger) << "onConnection: " << *client;
}


}
