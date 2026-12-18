#pragma once
#include "bem/latency.hpp"
#include <chrono>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
    std::function<void()> on_connected;
};
struct WebSocketStats {
    std::uint64_t messages{0}, heartbeats_sent{0}, heartbeat_replies{0}, heartbeat_errors{0};
    LatencyHistogram heartbeat_rtt;
};

struct HttpRequest {
    std::string method{"GET"};
    std::string host;
    std::string path;
    std::vector<std::pair<std::string,std::string>> headers;
    std::string body;
};
struct HttpResponse {
    int status{0};
    std::string body;
    int used_weight_1m{-1};
    int retry_after_seconds{-1};
};
// HTTPS transport returns non-200 responses to the caller; it never retries a write.
// Callers must not log headers, signed URLs, request bodies or raw error responses.
HttpResponse https_request(const HttpRequest& request);
// Public read-only convenience wrapper used by capture.
std::string https_get(std::string_view host, std::string_view path);
// Returns normally only after stop is requested; a blocked receive is aborted promptly.
// Throws when the connection fails, the server closes it or a heartbeat goes unanswered.
// Stream messages reach on_message; heartbeat replies do not. stats is written by this
// call's threads only and may be read once it has returned.
void websocket_read(std::string_view host, std::string_view path, std::stop_token stop,
                    const std::function<void(std::string_view)>& on_message,
                    const WebSocketOptions& options = {}, WebSocketStats* stats = nullptr);
} // namespace bem
