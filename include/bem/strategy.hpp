#pragma once
#include "bem/paper.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace bem {
// Design §3 Order Intent: what a strategy wants, before any venue acts on it. Paper,
// backtest and a future live adapter consume the same intents.
struct OrderIntent {
    enum class Action { Place, Cancel };
    Action action{Action::Place};
    PaperSide side{PaperSide::Buy};
    std::int64_t price_ticks{0},qty_steps{0};
    std::uint64_t order_id{0};   // Cancel only
    std::string_view reason;     // static text, kept with the decision
};
struct StrategyContext {
    const MarketEngine& market;
    const Health& health;
    std::int64_t now_ns{0};
    std::int64_t position_steps{0};
    // The order exposed at the venue on each side ([0] buy, [1] sell), or null; the paper
    // broker allows one per side (PaperBroker::active).
    std::array<const PaperOrder*,2> active{};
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
};
class TouchQuoter final : public Strategy {
public:
    explicit TouchQuoter(TouchQuoterConfig config);
    void on_market(const StrategyContext& context,std::vector<OrderIntent>& out) override;
    [[nodiscard]] const TouchQuoterConfig& config() const noexcept { return config_; }
private:
    // The gate signal from the side's point of view; +infinity without a gate.
    [[nodiscard]] double signal(PaperSide side,const Features& features) const noexcept;
    TouchQuoterConfig config_;
};
std::string_view gate_name(TouchQuoterConfig::Gate gate) noexcept;
} // namespace bem
