#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace bem {
// All exchange decimal strings are stored as 1e-8 atoms. A symbol's PRICE_FILTER
// and LOT_SIZE define the grid; floating point never determines order legality.
constexpr std::int64_t kAtomScale = 100'000'000;
std::int64_t parse_atoms(std::string_view value);
std::string format_atoms(std::int64_t atoms);
// Exact sign of a*b - c*d for non-negative operands, without a 128-bit integer type.
int compare_products(std::int64_t a, std::int64_t b, std::int64_t c, std::int64_t d);

struct Grid {
    std::int64_t tick_atoms{0};
    std::int64_t step_atoms{0};
    std::int64_t min_qty_atoms{0};
    std::int64_t min_notional_atoms{0};
    [[nodiscard]] std::int64_t price_ticks(std::string_view text) const;
    [[nodiscard]] std::int64_t qty_steps(std::string_view text) const;
    [[nodiscard]] std::int64_t price_atoms(std::int64_t ticks) const;
    [[nodiscard]] std::int64_t qty_atoms(std::int64_t steps) const;
    void validate() const;
};
} // namespace bem
