#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace bem {
// event_mono_ns fields: the exchange event time on the local monotonic clock (receive time
// minus the clock-corrected message age; see bem/clock.hpp). 0 means not aligned.
struct Level { std::int64_t price_ticks{0}; std::int64_t qty_steps{0}; };
struct DepthDelta {
    std::uint64_t first{0}, last{0}, previous{0};
    std::int64_t exchange_time_ms{0}, receive_mono_ns{0}, event_mono_ns{0};
    std::vector<Level> bids, asks;
};
struct DepthSnapshot {
    std::uint64_t last_update_id{0};
    std::vector<Level> bids, asks;
};
struct BookTicker {
    std::uint64_t update_id{0}; // order book update ID ("u"); 0 when absent
    std::int64_t bid_ticks{0}, ask_ticks{0}, bid_steps{0}, ask_steps{0};
    std::int64_t exchange_time_ms{0}, receive_mono_ns{0}, event_mono_ns{0};
};
struct AggTrade {
    std::uint64_t id{0};
    std::int64_t price_ticks{0}, qty_steps{0};
    // Binance "nq": quantity without fills against RPI orders. RPI liquidity is absent
    // from public depth, so only this part provably traded against displayed orders.
    // Equals qty_steps when the field is absent.
    std::int64_t normal_qty_steps{0};
    std::int64_t exchange_time_ms{0}, receive_mono_ns{0}; // exchange_time_ms is trade time T
    std::int64_t event_time_ms{0};                          // push time E; equals T when absent
    std::int64_t event_mono_ns{0};                          // trade time T on the local clock
    bool buyer_is_maker{false};
};
struct MarkPrice {
    std::int64_t mark_atoms{0}, index_atoms{0}, funding_rate_atoms{0};
    std::int64_t exchange_time_ms{0}, next_funding_utc_ms{0}, receive_mono_ns{0};
};
// Freshest best bid/ask known to the engine: the synced L2 top, or a bookTicker that
// reports a later order book update. Ordered by update ID, never mixed within one side
// pair (design §6: bookTicker is the timely BBO observation; L2 stays the depth truth).
struct TopOfBook {
    enum class Source : std::uint8_t { None, Depth, Ticker };
    Source source{Source::None};
    std::uint64_t update_id{0};
    std::int64_t bid_ticks{0}, bid_steps{0}, ask_ticks{0}, ask_steps{0};
    std::int64_t exchange_time_ms{0}, receive_mono_ns{0};
    [[nodiscard]] bool valid() const noexcept {
        return source!=Source::None && bid_ticks>0 && ask_ticks>bid_ticks && bid_steps>0 && ask_steps>0;
    }
};
enum class DataState { Buffering, Synced, Invalid };
// Result of offering a REST snapshot to the buffered diff stream (USDⓈ-M local book rules).
enum class BridgeStatus { Synced, AwaitingEvents, SnapshotTooOld, Failed };
} // namespace bem
