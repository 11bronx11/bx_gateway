#pragma once

#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace bronx {
class BxSocket;
namespace gateway {

class ReqCtx;

struct SsePolicy {
    uint32_t readIdleMs = 0;
    uint32_t writeMs = 0;
    uint32_t maxMs = 0;
    bool noBuffer = false;
};

struct SseEvent {
    std::optional<std::string> data;
    std::optional<std::string> event;
    std::optional<std::string> id;
    std::optional<uint64_t> retryMs;
};

class SseWriter {
public:
    static bool encode(const SseEvent& event, size_t limit, std::string& out);
};

enum class SsePush { OK, FULL, CLOSED, INVALID };

class SseQueue {
public:
    explicit SseQueue(size_t eventBytes = 64 * 1024, size_t queueBytes = 256 * 1024);
    ~SseQueue();
    SseQueue(const SseQueue&) = delete;
    SseQueue& operator=(const SseQueue&) = delete;

    // Full 队列显式返回背压。waitMs > 0 时允许 Fiber 等空位。
    SsePush push(const SseEvent& event, uint32_t waitMs = 0);
    void finish();

private:
    friend bool sendSse(ReqCtx&, const std::shared_ptr<SseQueue>&, uint32_t, const SsePolicy&);
    void cancel();
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};

// 由当前 handler Fiber 串行发送。生产者只持有队列。
bool sendSse(ReqCtx& ctx, const std::shared_ptr<SseQueue>& queue,
             uint32_t heartbeatMs = 15000, const SsePolicy& policy = {});

bool isSse(std::string_view contentType);

enum class SseEnd : uint8_t {
    NORMAL, UPSTREAM, DOWNSTREAM, READ_TIMEOUT, WRITE_TIMEOUT, LIFETIME, STOP, COUNT
};
const char* sseEndName(SseEnd end);

class SseWatch {
public:
    SseWatch(const std::shared_ptr<BxSocket>& client, const std::shared_ptr<BxSocket>& upstream,
             uint32_t maxMs, std::function<void()> wake = {});
    ~SseWatch();
    SseWatch(const SseWatch&) = delete;
    SseWatch& operator=(const SseWatch&) = delete;

    void established(uint64_t headMs);
    void firstBody();
    SseEnd finish(SseEnd result);
    SseEnd reason() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

} // namespace gateway
} // namespace bronx
