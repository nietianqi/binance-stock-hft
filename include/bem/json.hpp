#pragma once
#include "bem/decimal.hpp"
#include "bem/rules.hpp"
#include "bem/types.hpp"
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace bem {
// Small bounded, zero-copy JSON scanner for the Binance fields used here. It
// validates nesting and quoting; it does not turn wire text into a heap DOM.
std::string_view json_member(std::string_view object, std::string_view name);
std::string_view json_string(std::string_view token);
std::uint64_t json_u64(std::string_view token);
std::int64_t json_i64(std::string_view token);
bool json_bool(std::string_view token);
std::vector<std::string> json_string_array(std::string_view token);
std::vector<std::int64_t> json_i64_array(std::string_view token);
std::vector<std::string_view> json_array_elements(std::string_view token,std::size_t max_elements=8192);

InstrumentRules parse_instrument_rules(std::string_view json, std::string_view expected_symbol);
Grid parse_exchange_grid(std::string_view json, std::string_view expected_symbol);
DepthSnapshot parse_depth_snapshot(std::string_view json, const Grid& grid);
DepthDelta parse_depth_delta(std::string_view json, std::string_view expected_symbol,
                             const Grid& grid, std::int64_t receive_mono_ns);
BookTicker parse_book_ticker(std::string_view json, std::string_view expected_symbol,
                              const Grid& grid, std::int64_t receive_mono_ns);
AggTrade parse_agg_trade(std::string_view json, std::string_view expected_symbol,
                         const Grid& grid, std::int64_t receive_mono_ns);
MarkPrice parse_mark_price(std::string_view json, std::string_view expected_symbol,
                           std::int64_t receive_mono_ns);
} // namespace bem
