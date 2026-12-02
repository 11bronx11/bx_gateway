#pragma once

#include <array>
#include <cstddef>
#include <memory>

namespace bronx{

class BxTlsConfig;
struct TlsPeer;

enum class TlsPhase { New, Handshaking, Established, Closing, Closed, Failed };
enum class TlsWant { None, Input, Output };
enum class TlsStage { Create, Handshake, Read, Write, Shutdown };
enum class TlsWhy { None, Verify, Protocol, Truncated, Io, Timeout, Cancelled, Resource };

struct TlsError{
    TlsStage stage = TlsStage::Create;
    TlsWhy why = TlsWhy::None;
    int sslError = 0;
    int sysError = 0;
    long verify = 0;
    std::array<unsigned long, 4> codes{};
    size_t ncode = 0;
};

struct TlsStep{
    TlsWant want = TlsWant::None;
    size_t bytes = 0;
    bool done = false;
    bool output = false;
    bool peerClosed = false;
    bool failed = false;
};

enum class TlsVersion { V12, V13 };

struct TlsInfo{
    TlsVersion version = TlsVersion::V12;
    bool http11 = false;
    bool sessionOffered = false;
    bool sessionReused = false;
    bool sentNotify = false;
    bool receivedNotify = false;
    bool flushedNotify = false;
};

class BxTls{
public:
    static std::unique_ptr<BxTls> Create(std::shared_ptr<const BxTlsConfig> cfg,
                                        const TlsPeer& peer, TlsError& error,
                                        size_t bioSize = 17 * 1024);
    ~BxTls();

    TlsStep handshake();
    // After WANT, repeat a write with the same address, contents and length.
    TlsStep read(void* buf, size_t len);
    TlsStep write(const void* buf, size_t len);
    TlsStep shutdown();

    size_t inputSpace() const;
    size_t putInput(const void* buf, size_t len);
    size_t takeOutput(void* buf, size_t len);
    void inputEof();

    TlsPhase phase() const;
    TlsError error() const;
    TlsInfo info() const;
    bool pendingInput() const;
    bool pendingOutput() const;

    // Commit client sessions after the handshake ciphertext has been sent.
    void confirmHandshake();

private:
    struct Impl;
    explicit BxTls(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}
