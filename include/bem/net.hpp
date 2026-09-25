#pragma once
#include "bem/latency.hpp"
#include <chrono>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

namespace bem {
struct WebSocketOptions {
    // Application-level liveness probe. Binance answers {"method":"LIST_SUBSCRIPTIONS"}
    // on the /public and /market routes; a missing reply means the connection is dead
    // even when the socket has not reported an error. Zero interval disables it. Once a
    // second stays far below the 10 incoming messages per second a stream accepts.
    std::chrono::milliseconds heartbeat_interval{1000};
    std::chrono::milliseconds heartbeat_timeout{2000};
    // Called on the receiving thread, in stream order, for every answered probe: proof
    // that the connection was alive even while the market sent nothing.
    std::function<void(std::int64_t rtt_ns)> on_heartbeat;
};
struct WebSocketStats {
    std::uint64_t messages{0}, heartbeats_sent{0}, heartbeat_replies{0}, heartbeat_errors{0};
    LatencyHistogram heartbeat_rtt;
};

// Read-only transport. Neither API accepts credentials or has an order route.
std::string https_get(std::string_view host, std::string_view path);
// Returns normally only after stop is requested; a blocked receive is aborted promptly.
// Throws when the connection fails, the server closes it or a heartbeat goes unanswered.
// Stream messages reach on_message; heartbeat replies do not. stats is written by this
// call's threads only and may be read once it has returned.
void websocket_read(std::string_view host, std::string_view path, std::stop_token stop,
                    const std::function<void(std::string_view)>& on_message,
                    const WebSocketOptions& options = {}, WebSocketStats* stats = nullptr);
} // namespace bem
