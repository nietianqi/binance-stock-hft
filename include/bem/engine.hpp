#pragma once
#include "bem/features.hpp"
#include "bem/rules.hpp"
#include <cstdint>
#include <string>
#include <string_view>

namespace bem {
enum class RunState { Bootstrap, Warmup, Ready, NoNewOrders };
// Health budgets. A quiet book is not stale: depth and bookTicker push only on change, so
// freshness is judged by stream liveness (any message or heartbeat reply) and by whether
// L2 keeps up with the update IDs bookTicker has already reported.
struct EngineConfig {
    std::int64_t public_liveness_ns{3'000'000'000}; // /public silent: depth, bookTicker, heartbeat
    std::int64_t depth_lag_ns{1'000'000'000};       // L2 still behind a reported bookTicker update
    std::int64_t stabilize_ns{500'000'000};         // warmup after every snapshot bridge (design §6)
    std::int64_t market_stale_ns{3'000'000'000};    // /market silent; markPrice@1s is the heartbeat
    std::int64_t mark_stale_ns{3'000'000'000};      // mark needed for PERCENT_PRICE
};
// {"public_liveness_ms":..,...}; parsing keeps defaults for absent fields.
std::string engine_config_json(const EngineConfig& config);
EngineConfig parse_engine_config(std::string_view json);
enum class Stream { Public, Market };

struct Health {
    RunState state{RunState::Bootstrap};
    std::string reason{"AWAITING_SNAPSHOT"};
    std::uint64_t depth_update_id{0}, generation{0};
    std::int64_t book_age_ns{0};   // since the last applied depth event (informational)
    std::int64_t top_age_ns{0};    // since the last top-of-book change
    std::int64_t public_age_ns{0}; // since the last /public message or heartbeat reply
    std::int64_t depth_lag_ns{0};  // L2 behind a reported bookTicker update for this long
    Features features;
};
std::string_view run_state_name(RunState state) noexcept;

// Read-only core. It cannot place orders and therefore cannot accidentally
// convert an uncalibrated signal into live account exposure.
class MarketEngine {
public:
    explicit MarketEngine(InstrumentRules rules, EngineConfig config = {});
    // A new connection generation: the book must be rebuilt from a new snapshot.
    void reconnect();
    bool on_depth(const DepthDelta& delta);
    BridgeStatus on_snapshot(const DepthSnapshot& snapshot, std::int64_t receive_mono_ns = 0);
    bool on_trade(const AggTrade& trade);
    void on_ticker(const BookTicker& ticker);
    void on_mark_price(const MarkPrice& mark);
    // Evidence that a stream is alive without market data, e.g. a heartbeat reply.
    void on_liveness(Stream stream, std::int64_t receive_mono_ns);
    [[nodiscard]] Health health(std::int64_t now_ns) const;
    [[nodiscard]] const OrderBook& book() const noexcept { return book_; }
    [[nodiscard]] const TopOfBook& top() const noexcept { return top_; }
    [[nodiscard]] const InstrumentRules& rules() const noexcept { return rules_; }
    [[nodiscard]] const EngineConfig& config() const noexcept { return config_; }
    [[nodiscard]] const Grid& grid() const noexcept { return rules_.grid; }
    [[nodiscard]] const MarkPrice& mark_price() const noexcept { return mark_; }
    [[nodiscard]] const BookTicker& ticker() const noexcept { return ticker_; }
    [[nodiscard]] const std::string& symbol() const noexcept { return rules_.symbol; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    // bookTicker and L2 compared at the same order book update ID (design §6).
    [[nodiscard]] std::uint64_t bbo_checks() const noexcept { return bbo_checks_; }
    [[nodiscard]] std::uint64_t bbo_mismatches() const noexcept { return bbo_mismatches_; }
    [[nodiscard]] bool bbo_faulted() const noexcept { return bbo_fault_; }
    [[nodiscard]] std::uint64_t flow_overflows() const noexcept { return features_.flow_overflows(); }
private:
    void after_book_change(std::int64_t receive_ns, std::int64_t exchange_ms);
    void set_top(const TopOfBook& top);
    void check_bbo();
    InstrumentRules rules_;
    EngineConfig config_;
    OrderBook book_;
    FeatureEngine features_;
    BookTicker ticker_;
    MarkPrice mark_;
    TopOfBook top_;
    std::uint64_t last_trade_id_{0}, generation_{0}, checked_ticker_id_{0};
    std::uint64_t bbo_checks_{0}, bbo_mismatches_{0};
    bool bbo_fault_{false};
    std::int64_t market_heartbeat_ns_{0}, public_heartbeat_ns_{0};
    std::int64_t bridge_started_ns_{0};
    // The oldest bookTicker update L2 has not reached yet, and the newest one seen.
    std::uint64_t lag_ticker_id_{0}, max_ticker_id_{0};
    std::int64_t lag_since_ns_{0}, max_ticker_ns_{0};
};
} // namespace bem
