#pragma once
#include "bem/decimal.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bem {

// The risk check is a final gate for a future signed order adapter. Every value in
// LiveAccountView must come from a fresh, reconciled private account snapshot.
struct LiveRiskLimits {
    bool enabled{false};
    std::vector<std::string> symbols;
    std::int64_t max_order_atoms{0}, max_symbol_atoms{0}, max_account_atoms{0};
    std::int64_t warning_loss_atoms{0}, stop_new_loss_atoms{0};
    std::int64_t hard_daily_loss_atoms{0}, hard_cumulative_loss_atoms{0};
    std::int64_t max_leverage{0};
};
LiveRiskLimits parse_live_risk_limits(std::string_view json);

struct LiveAccountView {
    bool reconciled{false}, fresh{false}, private_stream_healthy{false};
    bool isolated{false}, one_way{false}, usdt_settled{false};
    bool actual_fees_known{false}, market_ready{false}, loss_baseline_known{false};
    bool unknown_orders{true}, hard_stop_latched{false}, cumulative_stop_latched{false};
    std::int64_t leverage{0};
    std::int64_t position_qty_atoms{0}; // signed quantity of this symbol
    // Both totals include resting, in-flight and all account positions at worst case.
    std::int64_t symbol_worst_notional_atoms{0}, account_worst_notional_atoms{0};
    // Maximum additional notional affordable after initial margin, fees and a safety reserve.
    std::int64_t affordable_additional_notional_atoms{0};
    std::int64_t daily_loss_atoms{0}, cumulative_loss_atoms{0}; // nonnegative, including unrealized loss
};
enum class LiveExitReason { None, EmergencyClose, RiskReduce, HardStop };
struct LiveOrderProposal {
    std::string_view symbol;
    bool buy{true}, reduce_only{false}, taker{false};
    LiveExitReason exit_reason{LiveExitReason::None};
    std::int64_t price_atoms{0}, qty_atoms{0};
};
struct LiveRiskDecision {
    bool allow{false}, warning{false}, cancel_all{false}, stop_new{false};
    std::string reason;
};
// This is deliberately fail-closed and contains no order transport. An adapter must
// persist loss latches, enforce an atomic shared reservation, and recheck just before send.
LiveRiskDecision check_live_order(const LiveRiskLimits& limits,
                                  const LiveAccountView& account,
                                  const LiveOrderProposal& order);
} // namespace bem
