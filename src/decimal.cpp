#include "bem/decimal.hpp"
#include <limits>
#include <stdexcept>

namespace bem {
std::int64_t parse_atoms(std::string_view value) {
    if (value.empty()) throw std::invalid_argument("empty decimal");
    bool negative = false;
    if (value.front() == '-') { negative = true; value.remove_prefix(1); }
    if (value.empty()) throw std::invalid_argument("missing decimal digits");
    std::int64_t whole = 0, fraction = 0;
    int fractional_digits = 0;
    bool dot = false, any = false;
    for (char c : value) {
        if (c == '.' && !dot) { dot = true; continue; }
        if (c < '0' || c > '9') throw std::invalid_argument("invalid decimal digit");
        any = true;
        if (!dot) {
            if (whole > (std::numeric_limits<std::int64_t>::max() / kAtomScale - 9) / 10)
                throw std::out_of_range("decimal overflow");
            whole = whole * 10 + (c - '0');
        } else {
            if (++fractional_digits > 8) throw std::invalid_argument("more than 8 decimal places");
            fraction = fraction * 10 + (c - '0');
        }
    }
    if (!any) throw std::invalid_argument("missing decimal digits");
    for (; fractional_digits < 8; ++fractional_digits) fraction *= 10;
    if (whole > (std::numeric_limits<std::int64_t>::max() - fraction) / kAtomScale)
        throw std::out_of_range("decimal overflow");
    const auto result = whole * kAtomScale + fraction;
    return negative ? -result : result;
}

namespace {
struct Wide { std::uint64_t hi, lo; };
Wide multiply(std::uint64_t a, std::uint64_t b) {
    constexpr std::uint64_t mask = 0xFFFF'FFFFu;
    const std::uint64_t p0 = (a & mask) * (b & mask), p1 = (a & mask) * (b >> 32);
    const std::uint64_t p2 = (a >> 32) * (b & mask), p3 = (a >> 32) * (b >> 32);
    const std::uint64_t mid = (p0 >> 32) + (p1 & mask) + (p2 & mask);
    return {p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32), (mid << 32) | (p0 & mask)};
}
}

int compare_products(std::int64_t a, std::int64_t b, std::int64_t c, std::int64_t d) {
    if (a < 0 || b < 0 || c < 0 || d < 0) throw std::invalid_argument("negative product operand");
    const auto x = multiply(static_cast<std::uint64_t>(a), static_cast<std::uint64_t>(b));
    const auto y = multiply(static_cast<std::uint64_t>(c), static_cast<std::uint64_t>(d));
    if (x.hi != y.hi) return x.hi < y.hi ? -1 : 1;
    if (x.lo != y.lo) return x.lo < y.lo ? -1 : 1;
    return 0;
}

std::string format_atoms(std::int64_t atoms) {
    if (atoms == std::numeric_limits<std::int64_t>::min()) throw std::out_of_range("decimal minimum");
    const bool negative = atoms < 0;
    if (negative) atoms = -atoms;
    std::string whole = std::to_string(atoms / kAtomScale);
    std::int64_t frac = atoms % kAtomScale;
    if (frac == 0) return (negative ? "-" : "") + whole;
    std::string suffix = std::to_string(frac);
    suffix.insert(0, 8 - suffix.size(), '0');
    while (!suffix.empty() && suffix.back() == '0') suffix.pop_back();
    return (negative ? "-" : "") + whole + "." + suffix;
}

void Grid::validate() const {
    if (tick_atoms <= 0 || step_atoms <= 0 || min_qty_atoms < 0 || min_notional_atoms < 0)
        throw std::invalid_argument("invalid symbol grid");
    if (min_qty_atoms % step_atoms != 0) throw std::invalid_argument("min quantity off grid");
}
std::int64_t Grid::price_ticks(std::string_view text) const {
    validate(); const auto atoms = parse_atoms(text);
    if (atoms <= 0 || atoms % tick_atoms) throw std::invalid_argument("price off grid");
    return atoms / tick_atoms;
}
std::int64_t Grid::qty_steps(std::string_view text) const {
    validate(); const auto atoms = parse_atoms(text);
    if (atoms < 0 || atoms % step_atoms) throw std::invalid_argument("quantity off grid");
    return atoms / step_atoms;
}
std::int64_t Grid::price_atoms(std::int64_t ticks) const {
    validate(); if (ticks < 0 || ticks > std::numeric_limits<std::int64_t>::max() / tick_atoms)
        throw std::out_of_range("price overflow");
    return ticks * tick_atoms;
}
std::int64_t Grid::qty_atoms(std::int64_t steps) const {
    validate(); if (steps < 0 || steps > std::numeric_limits<std::int64_t>::max() / step_atoms)
        throw std::out_of_range("quantity overflow");
    return steps * step_atoms;
}
} // namespace bem
