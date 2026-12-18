#pragma once
#include "bem/decimal.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bem {
// Immutable per-symbol rules from USDⓈ-M exchangeInfo (design §5). A zero bound means
// the exchange disabled that check. Unknown filters are kept so that new orders stop
// until the adapter understands them.
struct InstrumentRules {
    std::string symbol;
    Grid grid;
    std::int64_t min_price_atoms{0}, max_price_atoms{0};
    std::int64_t max_qty_atoms{0};
    std::int64_t market_step_atoms{0}, market_min_qty_atoms{0}, market_max_qty_atoms{0};
    std::int64_t percent_up_atoms{0}, percent_down_atoms{0};
    std::int64_t max_num_orders{0};
    bool limit_order{false}, market_order{false}, post_only_gtx{false}, ioc{false};
    std::string position_control_side;
    std::vector<std::string> unknown_filters;

    // Empty when the symbol accepts new post-only LIMIT orders.
    [[nodiscard]] std::string order_block_reason() const;
    // PERCENT_PRICE only; mark_atoms <= 0 means no mark price is known yet.
    [[nodiscard]] std::string check_percent_price(bool buy, std::int64_t price_ticks,
                                                  std::int64_t mark_atoms) const;
    // Every exchange check for a post-only LIMIT order; empty when the order is legal.
    [[nodiscard]] std::string check_limit_order(bool buy, std::int64_t price_ticks,
                                                std::int64_t qty_steps, std::int64_t mark_atoms,
                                                std::size_t open_orders) const;
};
} // namespace bem
