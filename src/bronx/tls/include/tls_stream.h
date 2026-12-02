#pragma once

#include "net_socket.h"
#include "stream.h"
#include "tls_config.h"

namespace bronx{

class TlsIo;
namespace gateway { class TlsTunnel; }

// A single Fiber owns the protocol. Another Fiber or thread may call close().
class BxTlsStream: public Stream{
public:
    using ptr = std::shared_ptr<BxTlsStream>;
    using TimePoint = std::chrono::steady_clock::time_point;
    struct Stats{
        uint64_t waits = 0;
        uint64_t shortWrites = 0;
    };

    static ptr Create(BxSocket::ptr sock, const BxTlsConfig::ptr& cfg,
                      const TlsPeer& peer, TlsError& error);
    ~BxTlsStream() override;

    int read(void* buf, size_t len) override;
    int write(const void* buf, size_t len) override;
    int write(const void* buf, size_t len, TimePoint due);
    void close() override;

    bool handshake(TimePoint due);
    bool shutdown(TimePoint due);
    bool closeNotify(TimePoint due);
    TlsError error() const;
    TlsInfo info() const;
    Stats stats() const { return stats_; }
    // Local transport state. A pool must also check its HTTP and idle I/O boundaries.
    bool reusable() const;
    bool checkIdle();

private:
    friend class TlsIo;
    friend class gateway::TlsTunnel;
    BxTlsStream(std::unique_ptr<TlsIo> io, std::unique_ptr<BxTls> tls,
                std::chrono::milliseconds timeout);

    int drive(TlsStage stage, const void* in, void* out, size_t len, TimePoint due,
              bool waitForNotify = true);
    int transfer(bool write, void* buf, size_t len, TimePoint due,
                 unsigned int& work);
    int fail(TlsStage stage, int err);
    TimePoint deadline(bool write) const;

    std::unique_ptr<TlsIo> io_;
    std::unique_ptr<BxTls> tls_;
    std::chrono::milliseconds timeout_;
    std::unique_ptr<unsigned char[]> buf_;
    std::atomic<bool> cancelled_{false};
    TlsError error_;
    Stats stats_;
    bool established_ = false;
    bool flushedNotify_ = false;
};

}
