#pragma once

#include "reactor.h"
#include "tls_test_util.h"
#include <future>

namespace bronx_test{

class BronxLoopback{
public:
    BronxLoopback(){
        using namespace bronx;
        listener = BxSocket::MakeTcpSocket();
        check(listener->bind(BxIpv4Address::Create("127.0.0.1", 0)) && listener->listen(),
              "create Bronx loopback listener");
        listener->setRecvTimeout(3000);
        address = listener->getLocalAddress();
    }

    bronx::BxIpAddress::ptr local() const {
        return std::dynamic_pointer_cast<bronx::BxIpAddress>(address);
    }

    bronx::BxSocket::ptr connect(){
        auto sock = bronx::BxSocket::MakeTcpSocket();
        check(sock->connect(address, 3000), "connect Bronx loopback");
        return sock;
    }

    bronx::BxSocket::ptr accept(){
        auto sock = listener->accept();
        check(bool(sock), "accept Bronx loopback");
        return sock;
    }

private:
    bronx::BxSocket::ptr listener;
    bronx::BxAddress::ptr address;
};

template<class Fn>
auto tls_task(bronx::BxIoManager& iom, Fn fn, int worker = -1){
    auto task = std::make_shared<std::packaged_task<decltype(fn())()>>(std::move(fn));
    auto result = task->get_future();
    iom.post([task]{ (*task)(); }, worker);
    return result;
}

inline auto tls_due(){
    return std::chrono::steady_clock::now() + std::chrono::seconds(3);
}

inline void tls_handshake(bronx::BxTlsStream& tls){
    const bool ok = tls.handshake(tls_due());
    check_tls(ok, tls.error(), "stream handshake");
}

inline void tls_shutdown(bronx::BxTlsStream& tls){
    const bool ok = tls.shutdown(tls_due());
    check_tls(ok, tls.error(), "stream shutdown");
}

}
