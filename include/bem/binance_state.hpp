#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bem {
struct BinancePosition {
    std::string symbol;
    std::int64_t quantity_atoms{0},mark_atoms{0},notional_atoms{0};
    std::int64_t entry_atoms{0},unrealized_atoms{0};
    bool isolated{false};
};
struct BinanceAccount {
    bool can_trade{false},single_asset{false},one_way{false};
    std::int64_t wallet_atoms{0},unrealized_atoms{0},available_atoms{0};
    std::vector<BinancePosition> positions;
    struct OpenOrder {
        std::string symbol,client_id,side,time_in_force;
        std::int64_t price_atoms{0},quantity_atoms{0},executed_atoms{0};
        bool reduce_only{false};
    };
    std::vector<OpenOrder> orders;
    std::size_t open_orders{0};
};
struct BinanceOrderUpdate {
    std::string symbol,client_id,status,execution_type,side;
    std::int64_t quantity_atoms{0},executed_atoms{0},last_fill_atoms{0};
    std::int64_t price_atoms{0},last_price_atoms{0},fee_atoms{0},realized_atoms{0};
    std::int64_t transaction_ms{0},trade_id{0};
    bool reduce_only{false};
};
enum class PrivateEventKind { Order, Account, TradeLite, ListenKeyExpired, Other };
struct PrivateEvent {
    PrivateEventKind kind{PrivateEventKind::Other};
    std::string event_type;
    BinanceOrderUpdate order;
    std::int64_t transaction_ms{0};
    std::string account_reason;
};
BinanceAccount parse_binance_account(std::string_view account_json,std::string_view mode_json,
                                     std::string_view positions_json,std::string_view orders_json);
PrivateEvent parse_private_event(std::string_view json);
} // namespace bem
