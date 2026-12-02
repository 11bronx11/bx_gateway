#pragma once

#include "tls_stream.h"
#include "fiber_sync.h"
#include "reactor.h"

namespace bronx::gateway {

// Owns one upgraded SSL and accepts one plaintext read and write at a time.
class TlsTunnel : public std::enable_shared_from_this<TlsTunnel> {
public:
    using ptr = std::shared_ptr<TlsTunnel>;

    static ptr Start(BxSocket::ptr sock, BxTlsStream::ptr tls);
    int read(void* buf, size_t len, BxTlsStream::TimePoint due);
    int write(const void* buf, size_t len, BxTlsStream::TimePoint due);
    bool closeWrite(BxTlsStream::TimePoint due);
    void cancel();
    void join();

private:
    struct Op {
        TlsStage stage;
        void* out;
        const void* in;
        size_t len;
        BxTlsStream::TimePoint due;
        int result = 0;
        int error = 0;
        bool done = false;
    };

    TlsTunnel(BxSocket::ptr sock, BxTlsStream::ptr tls, BxIoManager& iom);
    int submit(Op& op);
    void signal();
    void complete(Op& op, int result, int error = 0);
    void run();
    int wait(unsigned int events, BxTlsStream::TimePoint due, uint64_t epoch);
    void finish(int error, TlsStage stage);

    BxSocket::ptr m_sock;
    BxTlsStream::ptr m_tls;
    BxIoManager& m_iom;
    int m_fd;
    std::shared_ptr<BxFdCtx> m_ctx;
    std::mutex m_mutex;
    FiberCondition m_ready;
    FiberCondition m_done;
    Op* m_read = nullptr;
    Op* m_write = nullptr;
    uint64_t m_epoch = 0;
    bool m_cancelled = false;
    bool m_finished = false;
    bool m_clean = false;
};

}
