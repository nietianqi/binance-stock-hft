#pragma once
#include "bem/clock.hpp"
#include "bem/engine.hpp"
#include "bem/latency.hpp"
#include "bem/net.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

namespace bem {
// Network and filesystem entry points of a capture. Production wires the WinHTTP or
// OpenSSL adapters; tests inject scripted feeds, disconnects and failing REST calls.
struct CaptureTransport {
    std::function<std::string(std::string_view host,std::string_view path)> https_get;
    std::function<void(std::string_view host,std::string_view path,std::stop_token stop,
                       const std::function<void(std::string_view)>& on_message,
                       const WebSocketOptions& options,WebSocketStats* stats)> websocket_read;
    // Bytes still available on the volume that holds the recording.
    std::function<std::uint64_t(const std::string& recording_path)> free_bytes;
};
struct CaptureConfig {
    std::string symbol;
    std::string output_path;
    std::string version{"dev"};
    std::chrono::milliseconds duration{60'000};
    std::chrono::milliseconds rotate_every{std::chrono::hours(23)};
    std::uint64_t min_free_bytes{1ull<<30};     // stop before the volume fills (design §12)
    std::chrono::milliseconds disk_check_every{std::chrono::seconds(1)};
    std::chrono::milliseconds clock_sync_every{std::chrono::minutes(1)};
    std::chrono::milliseconds progress_every{std::chrono::seconds(5)};
    // Recovery pacing; tests shorten these so fault paths run in milliseconds. Snapshot
    // retries back off from snapshot_retry up to reconnect_max; a book still unsynced
    // bootstrap_timeout after its first depth event is rebuilt on new connections.
    std::chrono::milliseconds snapshot_retry{500};
    std::chrono::milliseconds reconnect_initial{250},reconnect_max{30'000};
    std::chrono::milliseconds bootstrap_timeout{30'000};
    WebSocketOptions websocket;
    EngineConfig engine;
    // Runs on the market core thread after each accepted frame. Must return promptly.
    std::function<void(const MarketEngine&,std::int64_t)> on_market;
};
// Reasons recorded in Control records, in CaptureReport::reconnects_by_reason order.
inline constexpr std::array<std::string_view,6> kReconnectReasons{
    "scheduled","public_stream","market_stream","bbo_mismatch","depth_invalid","bootstrap_timeout"};
enum class CaptureStop { Duration, Interrupted, DiskLow };
std::string_view capture_stop_name(CaptureStop stop) noexcept;
struct CaptureReport {
    CaptureStop stop{CaptureStop::Duration};
    bool synced{false};                 // the final connection generation is synced
    std::string signal_at_last_frame;
    std::uint64_t update_id{0};
    std::uint64_t frames{0},depth_frames{0},reconnects{0},depth_resyncs{0};
    std::uint64_t synced_generations{0},heartbeats{0};
    std::array<std::uint64_t,kReconnectReasons.size()> reconnects_by_reason{};
    std::uint64_t snapshot_requests{0},snapshot_http_failures{0},clock_failures{0};
    std::array<std::uint64_t,4> bridge_results{}; // indexed by BridgeStatus
    std::uint64_t stale_events_dropped{0},pruned_levels{0},bbo_checks{0},bbo_mismatches{0};
    std::array<StreamStats,4> streams{};          // kStreamNames order
    ClockEstimate clock;                          // latest sample
    std::uint64_t free_bytes{0};                  // at the last check
    WebSocketStats public_ws,market_ws;
    LatencyHistogram queue_delay,record_cost,core_cost,snapshot_cost;
    // A capture whose data needs no caveat: final book synced, no depth rebuild, no BBO
    // mismatch, and not stopped by the disk watermark.
    [[nodiscard]] bool clean() const noexcept;
    // 0 clean; 3 usable with caveats (see clean()); 2 no generation ever synchronized.
    [[nodiscard]] int exit_code() const noexcept;
};
struct CaptureProgress {
    std::uint64_t frames{0},reconnects{0},free_bytes{0};
    RunState state{RunState::Bootstrap};
};
// Records public market data into config.output_path until the duration elapses,
// interrupted becomes true, or free space falls below the watermark. Stream failures,
// sequence gaps, failed bridges, BBO mismatches, bootstrap timeouts and scheduled
// rotations reconnect and rebuild the book under a Control record; REST failures are
// retried with backoff. Unrecoverable faults throw: queue overflow, unparsable market
// data, recording errors and an ingress sequence gap.
CaptureReport run_capture(const CaptureConfig& config,const CaptureTransport& transport,
                          const std::atomic<bool>& interrupted,
                          const std::function<void(const CaptureProgress&)>& progress={});
} // namespace bem
