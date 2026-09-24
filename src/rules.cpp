#include "bem/rules.hpp"

namespace bem {
std::string InstrumentRules::order_block_reason() const {
    if (!unknown_filters.empty()) return "unknown exchange filter " + unknown_filters.front();
    if (!limit_order) return "LIMIT is not listed in orderTypes";
    if (!post_only_gtx) return "GTX is not listed in timeInForce";
    if (!position_control_side.empty() && position_control_side != "NONE")
        return "POSITION_RISK_CONTROL " + position_control_side;
    return {};
}

std::string InstrumentRules::check_percent_price(bool buy, std::int64_t price_ticks,
                                                 std::int64_t mark_atoms) const {
    if (percent_up_atoms <= 0 && percent_down_atoms <= 0) return {};
    if (mark_atoms <= 0) return "mark price unavailable for PERCENT_PRICE";
    const auto price = grid.price_atoms(price_ticks);
    // USDⓈ-M: BUY price <= mark * multiplierUp, SELL price >= mark * multiplierDown.
    if (buy && percent_up_atoms > 0 &&
        compare_products(price, kAtomScale, mark_atoms, percent_up_atoms) > 0)
        return "price above PERCENT_PRICE multiplierUp";
    if (!buy && percent_down_atoms > 0 &&
        compare_products(price, kAtomScale, mark_atoms, percent_down_atoms) < 0)
        return "price below PERCENT_PRICE multiplierDown";
    return {};
}

std::string InstrumentRules::check_limit_order(bool buy, std::int64_t price_ticks,
                                               std::int64_t qty_steps, std::int64_t mark_atoms,
                                               std::size_t open_orders) const {
    if (auto blocked = order_block_reason(); !blocked.empty()) return blocked;
    if (price_ticks <= 0 || qty_steps <= 0) return "non-positive price or quantity";
    const auto price = grid.price_atoms(price_ticks);
    const auto qty = grid.qty_atoms(qty_steps);
    if (min_price_atoms > 0 && price < min_price_atoms) return "price below PRICE_FILTER minPrice";
    if (max_price_atoms > 0 && price > max_price_atoms) return "price above PRICE_FILTER maxPrice";
    if (qty < grid.min_qty_atoms) return "quantity below LOT_SIZE minQty";
    if (max_qty_atoms > 0 && qty > max_qty_atoms) return "quantity above LOT_SIZE maxQty";
    if (compare_products(price, qty, grid.min_notional_atoms, kAtomScale) < 0)
        return "notional below MIN_NOTIONAL";
    if (auto percent = check_percent_price(buy, price_ticks, mark_atoms); !percent.empty()) return percent;
    if (max_num_orders > 0 && open_orders >= static_cast<std::size_t>(max_num_orders))
        return "MAX_NUM_ORDERS reached";
    return {};
}
} // namespace bem
