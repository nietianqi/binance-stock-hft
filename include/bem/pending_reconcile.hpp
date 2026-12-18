#pragma once
#include "bem/binance_rest.hpp"
#include "bem/live_ledger.hpp"
#include <chrono>
#include <string>
#include <string_view>

namespace bem {
// Read-only exchange checks followed by a local ledger update. Never submits
// or cancels an order. Throws without clearing the intent on any uncertainty.
std::string reconcile_one_pending_order(BinanceRest& rest,LiveLedger& ledger,
    std::string_view symbol,std::chrono::milliseconds interval=std::chrono::milliseconds(1000));
}
