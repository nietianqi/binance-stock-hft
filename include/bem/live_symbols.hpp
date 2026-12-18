#pragma once
#include "bem/decimal.hpp"
#include "bem/json.hpp"
#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace bem {
// One account-wide ledger and one active market feed: a carried position always
// takes priority over the round-robin watchlist. Other account activity is unsafe.
inline std::string select_live_symbol(const std::vector<std::string>& symbols,
                                      std::string_view positions_json,
                                      std::string_view orders_json,
                                      std::size_t next_index){
    if(symbols.empty())throw std::invalid_argument("empty live symbol watchlist");
    std::string occupied;
    for(const auto row:json_array_elements(positions_json,2000)){
        const auto qty=json_member(row,"positionAmt");
        if(qty.empty())throw std::runtime_error("position quantity missing");
        if(parse_atoms(json_string(qty))==0)continue;
        const auto symbol=std::string(json_string(json_member(row,"symbol")));
        if(std::find(symbols.begin(),symbols.end(),symbol)==symbols.end()||
           (!occupied.empty()&&occupied!=symbol))
            throw std::runtime_error("position outside single active live symbol");
        occupied=symbol;
    }
    for(const auto row:json_array_elements(orders_json,2000)){
        const auto symbol=std::string(json_string(json_member(row,"symbol")));
        if(occupied.empty()||symbol!=occupied)
            throw std::runtime_error("open order without matching carried position");
    }
    return occupied.empty()?symbols[next_index%symbols.size()]:occupied;
}
} // namespace bem
