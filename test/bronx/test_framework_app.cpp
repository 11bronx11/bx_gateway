#include "app.h"
#include "async_logger.h"
#include "config.h"
#include "cpu_pool.h"
#include "sock_stream.h"
#include "tcp_listener.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>

using namespace bronx;

namespace {
auto revision = BxConfig::Lookup<int>("probe.revision", 0);
auto throwReload = BxConfig::Lookup<int>("probe.throw_reload", 0);
std::atomic<int> reloads{0}, freshMode{-1}, freshTasks{0};
int mode(BxScheduler::Mode value) { return value == BxScheduler::Mode::WorkStealing; }

class Server : public BxTcpServer {
public:
    Server(BxIoManager* io, BxIoManager* accept) : BxTcpServer(io, accept), io_(io) {}
private:
    void onConnection(BxSocket::ptr client) override {
        BxSocketStream stream(client, false);
        for (;;) {
            std::string id;
            char ch;
            while (stream.readExact(&ch, 1) == 1 && ch != '\n' && id.size() < 80)
                id += ch;
            if (id.empty() || id.size() >= 80 || ch != '\n'
                || !std::all_of(id.begin(), id.end(), [](unsigned char c) {
                    return std::isalnum(c) || c == '-';
                })) return;
            auto logger = BRONX_LOG_NAME("probe");
            BRONX_LOG_DEBUG(logger) << "probe:" << id << ":DEBUG";
            BRONX_LOG_INFO(logger) << "probe:" << id << ":INFO";
            BRONX_LOG_WARN(logger) << "probe:" << id << ":WARN";
            std::ostringstream response;
            response << "{\"id\":\"" << id << "\",\"revision\":" << revision->getValue()
                     << ",\"reloads\":" << reloads.load()
                     << ",\"existing\":" << mode(io_->getMode())
                     << ",\"default\":" << mode(BxScheduler::DefaultMode())
                     << ",\"fresh\":" << freshMode.load()
                     << ",\"fresh_tasks\":" << freshTasks.load()
                     << ",\"pool_threads\":" << BxCpuPool::GetDefaultPtr()->threadCount()
                     << ",\"recv_timeout\":" << client->getRecvTimeout() << "}\n";
            auto text = response.str();
            if (stream.writeExact(text.data(), text.size()) != int(text.size())) return;
        }
    }
    BxIoManager* io_;
};

class App : public BxApplication {
    bool onStart() override {
        io_ = std::make_unique<BxIoManager>(2, "probe-io");
        accept_ = std::make_unique<BxIoManager>(1, "probe-accept");
        server_ = std::make_shared<Server>(io_.get(), accept_.get());
        if (!server_->bind(BxIpAddress::Create("127.0.0.1", 0)) || !server_->start())
            return false;
        auto addr = std::dynamic_pointer_cast<BxIpAddress>(server_->getSocks()[0]->getLocalAddress());
        const char* ready = std::getenv("BRONX_ABSTRACTION_READY");
        if (!ready || !addr) return false;
        std::ofstream out(ready);
        out << addr->getPort() << '\n';
        return bool(out);
    }
    void onReload() override {
        ++reloads;
        if (throwReload->getValue() == 1) throw std::runtime_error("reload hook probe");
        if (throwReload->getValue() == 2) throw 42;
        BxIoManager fresh(2, "probe-new");
        freshMode = mode(fresh.getMode());
        if (!fresh.post([] { ++freshTasks; })) throw std::runtime_error("fresh post rejected");
        fresh.stop();
    }
    void onStopBegin() override {
        if (server_) {
            server_->drain(1000);
            if (!server_->waitDrain(3000)) throw std::runtime_error("server drain timeout");
        }
        BRONX_LOG_ERROR(BRONX_LOG_ROOT()) << "probe-stop-begin";
    }
    void onStopEnd() override {
        if (BxCpuPool::GetDefaultPtr()) throw std::runtime_error("CPU pool still alive");
        if (accept_) accept_->stop();
        if (io_) io_->stop();
        if (server_ && (server_->getActiveConnectionCount() || !server_->getConnections().empty()))
            throw std::runtime_error("connections remain");
        BRONX_LOG_ERROR(BRONX_LOG_ROOT()) << "probe-stop-end";
        BRONX_LOG_WARN(BRONX_LOG_NAME("probe")) << "probe-final-flush";
        server_.reset();
        accept_.reset();
        io_.reset();
    }
    std::unique_ptr<BxIoManager> io_, accept_;
    std::shared_ptr<Server> server_;
};
}

int main(int argc, char** argv) {
    App app;
    if (!app.init(argc, argv)) return 2;
    return app.run();
}
