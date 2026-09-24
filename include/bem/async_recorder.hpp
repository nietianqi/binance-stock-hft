#pragma once
#include "bem/record.hpp"
#include "bem/spsc.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace bem {
// One producer (the symbol core), one disk worker. Market data is flushed to the OS
// whenever the queue drains and at least flush_interval has passed; unlike an
// order-intent WAL it is not durable on every event.
class AsyncRecorder {
public:
    explicit AsyncRecorder(const std::string& path,
                           std::chrono::milliseconds flush_interval=std::chrono::milliseconds(200));
    ~AsyncRecorder();
    AsyncRecorder(const AsyncRecorder&)=delete;
    AsyncRecorder& operator=(const AsyncRecorder&)=delete;
    void append(RecordKind kind,std::string payload,std::int64_t mono_ns,std::int64_t utc_ns,
                std::uint64_t seq=0);
    void close();
    [[nodiscard]] bool failed() const noexcept {return failed_.load(std::memory_order_acquire);}
    [[nodiscard]] std::string error() const;
private:
    struct Pending {
        RecordKind kind{};
        std::uint64_t seq{};
        std::int64_t mono_ns{},utc_ns{};
        std::string payload;
    };
    RecordWriter writer_;
    std::chrono::milliseconds flush_interval_;
    SpscRing<Pending,4096> queue_;
    std::atomic<bool> closing_{false},failed_{false};
    std::atomic<std::uint64_t> wake_generation_{0};
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::string error_;
    std::jthread worker_;
};
} // namespace bem
