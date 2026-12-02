#include "gateway.h"
#include "conn.h"
#include "conf.h"
#include "log.h"
#include "reactor.h"
#include "offload.h"
#include "guard.h"
#include "pull.h"
#include "report.h"
#include <yaml-cpp/yaml.h>

namespace bronx {
namespace gateway {

static bronx::BxLogger::ptr g_logger = BRONX_LOG_NAME("system");

namespace {

struct IpCfg {
    std::string submit;
    std::string subscribe;
    std::string instance = "gw-1";
};

struct Loaded {
    ConfigSnapshot::ptr cfg;
    std::string address;
    IpCfg ip;
    bronx::ipban::StaticPolicy policy;
    std::shared_ptr<bronx::ipban::Reporter> reporter;
};

static IpCfg readIpCfg(const YAML::Node& root) {
    IpCfg out;
    if(!root["ip_policy"]) return out;
    const auto& p = root["ip_policy"];
    if(p["submit_sock"]) out.submit = p["submit_sock"].as<std::string>();
    if(p["subscribe_sock"]) out.subscribe = p["subscribe_sock"].as<std::string>();
    if(p["instance_id"]) out.instance = p["instance_id"].as<std::string>();
    return out;
}

} // namespace

std::shared_ptr<bronx::ipban::Guard> GatewayServer::ipGuard() {
    std::lock_guard lk(m_cfgMtx);
    if(!m_guard) m_guard = std::make_shared<bronx::ipban::Guard>();
    return m_guard;
}

void GatewayServer::setReporter(std::shared_ptr<bronx::ipban::Reporter> r) {
    std::lock_guard lk(m_cfgMtx);
    m_reporter = std::move(r);
}

std::shared_ptr<bronx::ipban::Reporter> GatewayServer::reporter() {
    std::lock_guard lk(m_cfgMtx);
    return m_reporter;
}

GatewayServer::GatewayServer(const GatewayOptions& opts,
                             bronx::BxIoManager* ioworker,
                             bronx::BxIoManager* acceptWorker)
    : bronx::BxTcpServer(ioworker, acceptWorker)
    , m_opts(opts)
    , m_tls(std::make_shared<TlsState>())
    , m_worker(ioworker) {
    type_ = "gateway";
    setRecvTimeout(m_opts.headerTimeoutMs);
}

GatewayServer::~GatewayServer() {
    std::shared_ptr<bronx::ipban::Reporter> reporter;
    std::shared_ptr<bronx::ipban::SyncClient> sync;
    {
        std::lock_guard lk(m_cfgMtx);
        reporter = std::move(m_reporter);
        sync = std::move(m_sync);
    }
    if(m_cfg) m_cfg->retire();
    if(reporter) reporter->stop();
    if(sync) sync->stop();
}

ConfigSnapshot::~ConfigSnapshot() {
    retire();
}

void ConfigSnapshot::prepare(BxIoManager* iom) {
    if(!iom) return;
    std::lock_guard lock(m_lifecycle);
    if(m_active || m_retired) return;
    m_active = std::make_shared<std::atomic<bool>>(false);
    if(tls) tls->prepare(*iom, m_active);
    if(!upstreams) return;
    for(const auto& [name, group] : upstreams->all()) {
        const auto& health = group->healthCheck();
        if(!health.enabled) continue;
        auto check = [active = m_active, weak = std::weak_ptr<UpstreamGroup>(group)] {
            if(active->load()) {
                if(auto group = weak.lock()) group->runHealthCheckOnce();
            }
        };
        healthTimers.push_back(iom->addTimer(health.intervalMs ? health.intervalMs : 5000, check, true));
        m_health.push_back(std::move(check));
    }
}

void ConfigSnapshot::activate(BxIoManager* iom) {
    if(!iom) return;
    std::lock_guard lock(m_lifecycle);
    if(m_retired || !m_active || m_active->exchange(true)) return;
    for(auto& job : m_health) {
        try {
            iom->post(std::move(job));
        } catch(const std::bad_alloc&) {
            // The recurring timer will retry.
        }
    }
    m_health.clear();
}

void ConfigSnapshot::retire() {
    std::lock_guard lock(m_lifecycle);
    if(m_retired) return;
    m_retired = true;
    if(m_active) m_active->store(false);
    m_health.clear();
    for(auto& timer : healthTimers) timer->cancel();
    healthTimers.clear();
    if(upstreams) {
        for(const auto& [name, group] : upstreams->all()) group->retire();
    }
    if(tls) tls->retire();
}

void GatewayServer::setConfig(ConfigSnapshot::ptr cfg) {
    ConfigSnapshot::ptr old;
    {
        std::lock_guard lk(m_cfgMtx);
        if(cfg == m_cfg) return;
        if(cfg) cfg->prepare(m_worker);
        old = std::exchange(m_cfg, std::move(cfg));
        if(m_cfg) m_cfg->activate(m_worker);
        ++m_reload;
    }
    if(old) old->retire();
}

bool GatewayServer::closeOnDrain() const {
    auto cfg = getConfig();
    return !cfg || !cfg->tls || (!cfg->tls->listener && !cfg->tls->hasUpstreams);
}

void GatewayServer::closeAllConnections() {
    m_tls->closeUpstreams();
    BxTcpServer::closeAllConnections();
}

void GatewayServer::drain(uint64_t timeoutMs) {
    BxTcpServer::drain(timeoutMs);
    auto cfg = getConfig();
    if(cfg) cfg->retire();
}

void GatewayServer::stop() {
    BxTcpServer::stop();
    auto cfg = getConfig();
    if(cfg) cfg->retire();
}

void GatewayServer::onConnection(BxSocket::ptr client) {
    auto snap = getConfig();
    auto config = snap ? snap->tls : nullptr;
    snap.reset();
    BxTlsStream::ptr tls;
    if(config && config->listener) {
        tls = m_tls->open(TlsDir::IN, client, config->listener, {},
                          config->inboundLimit, std::chrono::steady_clock::now() + config->handshake);
        if(!tls) return;
    }
    auto shutdown = config ? config->shutdown : std::chrono::milliseconds(500);
    GatewayConnection conn(client, this, tls, shutdown);
    conn.process();
    if(tls && client->isConnected() && tls->error().why == TlsWhy::None) {
        tls->shutdown(std::chrono::steady_clock::now() + config->shutdown);
    }
}

bool GatewayServer::reload(const std::string& cfgPath) {
    std::string path;
    uint64_t serial;
    struct Result {
        TlsState& state;
        bool ok = false;
        ~Result() { state.reload(ok); }
    } result{*m_tls};
    std::string oldSubmit;
    std::shared_ptr<bronx::ipban::Reporter> oldReporter;
    {
        std::lock_guard lk(m_cfgMtx);
        path = cfgPath.empty() ? m_cfgPath : cfgPath;
        oldSubmit = m_submitPath;
        oldReporter = m_reporter;
        serial = ++m_reload;
    }
    try {
        // reload 会做阻塞活:YAML::LoadFile(文件 IO) + ResolveOneIp(getaddrinfo,未 hook,
        // 真阻塞线程)。若就地在 reactor worker 协程里跑,会钉死该 worker(main 仅 iom(4),
        // 业务+admin 共享),reload-under-load 抖动。故 offload 到 CpuPool 跑,当前协程 eventfd
        // 等结果、期间让出——阻塞离开 reactor。
        bronx::BxIoManager* iom = bronx::BxIoManager::Current();
        auto guard = ipGuard();
        auto loaded = bronx::offload([path, guard, oldSubmit, oldReporter, tlsState = m_tls]() {
            YAML::Node root = YAML::LoadFile(path);
            Loaded out;
            if(auto server = root["server"]; server && server["address"]) {
                out.address = server["address"].as<std::string>();
            }
            out.ip = readIpCfg(root);
            if(!out.ip.submit.empty() && out.ip.submit == oldSubmit && oldReporter) {
                out.reporter = oldReporter;
            } else if(!out.ip.submit.empty()) {
                bronx::ipban::ReportOpts opts;
                opts.submitPath = out.ip.submit;
                out.reporter = std::make_shared<bronx::ipban::Reporter>(opts);
            }
            out.cfg = GatewayConfig::BuildSnapshotFromYaml(
                root, nullptr, guard, out.reporter, &out.policy, tlsState);
            return out;
        });
        if(!loaded.cfg) {
            BRONX_LOG_ERROR(g_logger) << "reload failed: BuildSnapshot returned null, path=" << path;
            return false;
        }

        bool swapReporter = false;
        bool swapSync = false;
        std::shared_ptr<bronx::ipban::SyncClient> nextSync;
        std::shared_ptr<bronx::ipban::Reporter> retiredReporter;
        std::shared_ptr<bronx::ipban::SyncClient> retiredSync;
        ConfigSnapshot::ptr old;
        {
            std::lock_guard lk(m_cfgMtx);
            if(isDraining() || serial != m_reload || (cfgPath.empty() && path != m_cfgPath)) {
                BRONX_LOG_WARN(g_logger) << "reload ignored stale path=" << path
                                         << ", current path=" << m_cfgPath;
                return false;
            }
            if(!isStop() && m_cfg && (m_address != loaded.address ||
                    bool(m_cfg->tls && m_cfg->tls->listener) != bool(loaded.cfg->tls->listener))) {
                BRONX_LOG_WARN(g_logger) << "listener address or TLS mode change requires restart";
                return false;
            }
            swapReporter = loaded.reporter != m_reporter;
            bool hasSync = !loaded.ip.subscribe.empty() || !m_subscribePath.empty();
            swapSync = hasSync && (loaded.ip.subscribe != m_subscribePath
                || loaded.ip.instance != m_instanceId
                || (!loaded.ip.subscribe.empty() && !m_sync));
            if((swapReporter || swapSync) && !iom) {
                BRONX_LOG_ERROR(g_logger) << "reload ip_policy needs an io manager";
                return false;
            }
            retiredReporter = swapReporter ? m_reporter : nullptr;
            retiredSync = swapSync ? m_sync : nullptr;
            if(!loaded.ip.subscribe.empty()) {
                if(swapSync) {
                    bronx::ipban::SyncOpts opts;
                    opts.subscribePath = loaded.ip.subscribe;
                    opts.instanceId = loaded.ip.instance;
                    nextSync = std::make_shared<bronx::ipban::SyncClient>(m_guard, opts);
                } else {
                    nextSync = m_sync;
                }
            }
            auto* worker = m_worker ? m_worker : iom;
            loaded.cfg->prepare(worker);
            m_guard->applyStatic(std::move(loaded.policy));
            old = std::exchange(m_cfg, loaded.cfg);
            m_address = std::move(loaded.address);
            m_reporter = loaded.reporter;
            m_sync = nextSync;
            m_submitPath = std::move(loaded.ip.submit);
            m_subscribePath = std::move(loaded.ip.subscribe);
            m_instanceId = std::move(loaded.ip.instance);
            if(!cfgPath.empty()) m_cfgPath = std::move(path);
            m_cfg->activate(worker);
        }
        if(old) old->retire();
        if(swapReporter && loaded.reporter) loaded.reporter->start(iom);
        if(swapSync && nextSync) nextSync->start(iom);
        if(retiredReporter) retiredReporter->stop();
        if(retiredSync) retiredSync->stop();
        BRONX_LOG_INFO(g_logger) << "gateway config reloaded from " << (cfgPath.empty() ? path : cfgPath);
        result.ok = true;
        return true;
    } catch(const std::exception& e) {
        BRONX_LOG_ERROR(g_logger) << "reload exception: " << e.what();
        return false;
    }
}

} // namespace gateway
} // namespace bronx
