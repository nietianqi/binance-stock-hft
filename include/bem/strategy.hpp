#pragma once
#include "bem/paper.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string_view>
#include <vector>

namespace bem {
// Design §3 Order Intent: what a strategy wants, before any venue acts on it. Paper,
// backtest and a future live adapter consume the same intents.
struct OrderIntent {
    enum class Action { Place, Cancel, Flatten };
    Action action{Action::Place};
    PaperSide side{PaperSide::Buy};
    std::int64_t price_ticks{0},qty_steps{0};
    std::uint64_t order_id{0};   // Cancel only
    std::string_view reason;     // static text, kept with the decision
    bool reduce_only{false};
};
struct StrategyContext {
    const MarketEngine& market;
    const Health& health;
    std::int64_t now_ns{0};
    std::int64_t position_steps{0};
    // The order exposed at the venue on each side ([0] buy, [1] sell), or null; the paper
    // broker allows one per side (PaperBroker::active).
    std::array<const PaperOrder*,2> active{};
    double position_entry_ticks{0};
    // Exact exchange entry price and fee rate for fee-aware live exits.
    std::int64_t position_entry_atoms{0};
    std::int64_t maker_fee_rate_atoms{0};
    std::int64_t existing_exit_fee_rate_atoms{0};
};
class Strategy {
public:
    virtual ~Strategy()=default;
    virtual void on_market(const StrategyContext& context,std::vector<OrderIntent>& out)=0;
};

// Research baseline, not a claim of edge (docs/STRATEGY.md). Joins the best bid and/or
// ask of the freshest top of book and manages the quote (design §7-§9):
//  - cancels everything while health is not READY (NO_NEW_ORDERS cancels makers);
//  - once the order is at least min_order_age old (hysteresis), re-quotes when the touch
//    is requote_ticks better than our price (behind_touch) or has left it
//    (ahead_of_touch: we would be alone at the price, or the market traded through it);
//  - cancels after order_ttl, a backstop that also gives up queue priority;
//  - with a gate, reads the signal from each side's point of view (positive favours
//    filling there: microprice offset or L1 OFI for the bid, their negation for the ask),
//    places while it is at least gate_entry and cancels once it falls below -gate_exit;
//    gate_exit > 0 keeps orders through small adverse flickers;
//  - never places a quote that would cross its own resting opposite quote.
struct TouchQuoterConfig {
    enum class Gate { None, Microprice, Ofi };
    bool buy{true},sell{true};
    std::int64_t qty_steps{100};
    std::int64_t max_abs_position_steps{100};
    std::int64_t requote_ticks{1};
    std::int64_t min_order_age_ns{200'000'000};
    std::int64_t order_ttl_ns{60'000'000'000};
    Gate gate{Gate::None};
    double gate_entry{0.0};    // bps for the microprice gate, quantity steps for OFI
    double gate_exit{0.0};     // same units; gate_entry + gate_exit >= 0
    std::size_t ofi_window{1}; // index into kFlowWindowsNs; 1 = 250ms
    // A bound on churn even when a signal flickers. Health/TTL cancellations are never throttled.
    std::uint32_t max_new_orders_per_minute_per_side{6};
    std::int64_t max_hold_ns{60'000'000'000LL};
    std::int64_t stop_ticks{2};
    // Zero retains the research strategy's existing exit policy.
    std::int64_t min_net_exit_bps{0};
    // LiveTrader counts acknowledged opening orders and permits one active order.
    bool live_managed_opening_orders{false};
};
// Lowest profitable SELL tick for a long, or highest profitable BUY tick for a short.
// Both entry and exit fees are included in the required net return.
std::int64_t net_profit_exit_ticks(std::int64_t entry_atoms,std::int64_t tick_atoms,
                                   std::int64_t entry_fee_rate_atoms,
                                   std::int64_t exit_fee_rate_atoms,
                                   std::int64_t target_bps,bool long_position);
class TouchQuoter final : public Strategy {
public:
    explicit TouchQuoter(TouchQuoterConfig config);
    void on_market(const StrategyContext& context,std::vector<OrderIntent>& out) override;
    [[nodiscard]] const TouchQuoterConfig& config() const noexcept { return config_; }
private:
    // The gate signal from the side's point of view; +infinity without a gate.
    [[nodiscard]] double signal(PaperSide side,const Features& features) const noexcept;
    TouchQuoterConfig config_;
    std::array<std::deque<std::int64_t>,2> recent_places_;
    std::int64_t position_since_ns_{0},last_position_steps_{0},last_flatten_attempt_ns_{0};
    bool emergency_latched_{false};
};
std::string_view gate_name(TouchQuoterConfig::Gate gate) noexcept;
} // namespace bem
