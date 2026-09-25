#pragma once
#include "bem/latency.hpp"
#include "bem/record.hpp"
#include "bem/types.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace bem {
// One GET /fapi/v1/time round trip: local UTC before and after, and the server's time.
struct ClockSample {
    std::int64_t server_ms{0};
    std::int64_t request_utc_ns{0}, response_utc_ns{0};
};
// Server time minus local UTC, assuming a symmetric round trip. The true offset lies
// within +/- uncertainty_ns, half the round trip.
struct ClockEstimate {
    std::int64_t offset_ns{0};
    std::int64_t uncertainty_ns{0};
    std::uint64_t samples{0};
};
[[nodiscard]] ClockEstimate estimate_clock(const ClockSample& sample);
std::string clock_sync_payload(const ClockSample& sample);
ClockSample parse_clock_sync(std::string_view payload);

// An exchange time on the local monotonic clock for a message received at
// (receive_mono_ns, receive_utc_ns): receive_mono minus the clock-corrected message age.
// Without a clock estimate the network part is unknown and taken as zero.
[[nodiscard]] std::int64_t exchange_to_mono(std::int64_t receive_mono_ns, std::int64_t receive_utc_ns,
                                            std::int64_t exchange_ms, const ClockEstimate& clock) noexcept;
// Sets event_mono_ns. An aggTrade is placed at its trade time T, which precedes the push
// time E by E - T (about 150ms on USDⓈ-M); that part needs no clock estimate.
void align_event_time(DepthDelta& delta, std::int64_t receive_utc_ns, const ClockEstimate& clock) noexcept;
void align_event_time(BookTicker& ticker, std::int64_t receive_utc_ns, const ClockEstimate& clock) noexcept;
void align_event_time(AggTrade& trade, std::int64_t receive_utc_ns, const ClockEstimate& clock) noexcept;

// Per-stream push statistics (design §4): arrival gaps on the local monotonic clock, and
// message age = local UTC receive time corrected by a recorded ClockEstimate minus the
// exchange event time E. Clock domains are compared only through that estimate (§5).
struct StreamStats {
    std::uint64_t count{0};
    std::int64_t last_receive_ns{0}, max_gap_ns{0};
    LatencyHistogram age;
    std::uint64_t aged{0}, negative_age{0}; // negative ages lie within the clock uncertainty
    void arrived(std::int64_t receive_mono_ns) noexcept;
    // Ignored until a clock estimate exists or when the event time is missing.
    void aged_by(std::int64_t receive_utc_ns, std::int64_t event_ms, const ClockEstimate& clock) noexcept;
};
inline constexpr std::array<const char*,4> kStreamNames{"depth","bookTicker","aggTrade","markPrice"};
// Index of the four market data record kinds in per-stream arrays; 4 for any other kind.
[[nodiscard]] std::size_t stream_index(RecordKind kind) noexcept;
} // namespace bem
