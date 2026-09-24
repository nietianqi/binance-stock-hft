#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace bem {
struct Level { std::int64_t price_ticks{0}; std::int64_t qty_steps{0}; };
struct DepthDelta {
    std::uint64_t first{0}, last{0}, previous{0};
    std::int64_t exchange_time_ms{0}, receive_mono_ns{0};
    std::vector<Level> bids, asks;
};
struct DepthSnapshot {
    std::uint64_t last_update_id{0};
    std::vector<Level> bids, asks;
};
struct BookTicker {
    std::uint64_t update_id{0}; // order book update ID ("u"); 0 when absent
    std::int64_t bid_ticks{0}, ask_ticks{0}, bid_steps{0}, ask_steps{0};
    std::int64_t exchange_time_ms{0}, receive_mono_ns{0};
};
struct AggTrade {
    std::uint64_t id{0};
    std::int64_t price_ticks{0}, qty_steps{0};
    // Binance "nq": quantity without fills against RPI orders. RPI liquidity is absent
    // from public depth, so only this part provably traded against displayed orders.
    // Equals qty_steps when the field is absent.
    std::int64_t normal_qty_steps{0};
    std::int64_t exchange_time_ms{0}, receive_mono_ns{0};
    bool buyer_is_maker{false};
};
struct MarkPrice {
    std::int64_t mark_atoms{0}, index_atoms{0}, funding_rate_atoms{0};
    std::int64_t exchange_time_ms{0}, next_funding_utc_ms{0}, receive_mono_ns{0};
};
enum class DataState { Buffering, Synced, Invalid };
// Result of offering a REST snapshot to the buffered diff stream (USDⓈ-M local book rules).
enum class BridgeStatus { Synced, AwaitingEvents, SnapshotTooOld, Failed };
} // namespace bem
