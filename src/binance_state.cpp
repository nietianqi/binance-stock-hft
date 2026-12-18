#include "bem/binance_state.hpp"
#include "bem/decimal.hpp"
#include "bem/json.hpp"
#include <cstdlib>
#include <stdexcept>

namespace bem {
namespace {
std::string_view field(std::string_view obj,std::string_view key){
    const auto value=json_member(obj,key);
    if(value.empty())throw std::invalid_argument("missing Binance state field: "+std::string(key));
    return value;
}
std::string str(std::string_view obj,std::string_view key){return std::string(json_string(field(obj,key)));}
std::int64_t exchange_atoms(std::string_view value){
    const auto dot=value.find('.');
    if(dot==std::string_view::npos||value.size()-dot-1<=8)return parse_atoms(value);
    const auto exact=value.substr(0,dot+9);
    auto rounded=parse_atoms(exact);
    bool discarded_nonzero=false;
    for(const char digit:value.substr(dot+9)){
        if(digit<'0'||digit>'9')throw std::invalid_argument("invalid exchange decimal digit");
        discarded_nonzero=discarded_nonzero||digit!='0';
    }
    // Floor signed state values: positive wallet/availability are never inflated,
    // and negative PnL/notional are never made less adverse by precision loss.
    if(value.front()=='-'&&discarded_nonzero)--rounded;
    return rounded;
}
std::int64_t atoms(std::string_view obj,std::string_view key){
    try{return exchange_atoms(json_string(field(obj,key)));}
    catch(const std::exception&){throw std::runtime_error("invalid Binance decimal field: "+std::string(key));}
}
std::int64_t optional_atoms(std::string_view obj,std::string_view key){
    const auto value=json_member(obj,key);
    return value.empty()||value=="null"?0:exchange_atoms(json_string(value));
}
}
BinanceAccount parse_binance_account(std::string_view account_json,std::string_view mode_json,
                                     std::string_view positions_json,std::string_view orders_json){
    BinanceAccount a;
    a.can_trade=json_bool(field(account_json,"canTrade"));
    a.single_asset=!json_bool(field(account_json,"multiAssetsMargin"));
    a.one_way=!json_bool(field(mode_json,"dualSidePosition"));
    a.wallet_atoms=atoms(account_json,"totalWalletBalance");
    a.unrealized_atoms=atoms(account_json,"totalUnrealizedProfit");
    a.available_atoms=atoms(account_json,"availableBalance");
    for(const auto p:json_array_elements(positions_json,4096)){
        const auto quantity=atoms(p,"positionAmt");
        if(!quantity)continue; // Zero-position entries omit some risk fields on the live API.
        const auto side=str(p,"positionSide");
        if(side!="BOTH")throw std::runtime_error("hedge position in one-way account");
        BinancePosition x;
        x.symbol=str(p,"symbol");x.quantity_atoms=quantity;
        x.mark_atoms=atoms(p,"markPrice");x.notional_atoms=atoms(p,"notional");
        x.entry_atoms=atoms(p,"entryPrice");x.unrealized_atoms=atoms(p,"unRealizedProfit");
        const auto margin=json_member(p,"marginType");
        x.isolated=!margin.empty()&&json_string(margin)=="isolated";
        a.positions.push_back(std::move(x));
    }
    for(const auto o:json_array_elements(orders_json,4096)){
        BinanceAccount::OpenOrder x;
        x.symbol=str(o,"symbol");x.client_id=str(o,"clientOrderId");x.side=str(o,"side");
        const auto tif=json_member(o,"timeInForce");
        if(!tif.empty())x.time_in_force=std::string(json_string(tif));
        x.price_atoms=atoms(o,"price");x.quantity_atoms=atoms(o,"origQty");
        x.executed_atoms=atoms(o,"executedQty");x.reduce_only=json_bool(field(o,"reduceOnly"));
        if(x.executed_atoms<0||x.executed_atoms>x.quantity_atoms)throw std::runtime_error("invalid open order quantity");
        a.orders.push_back(std::move(x));
    }
    a.open_orders=a.orders.size();
    return a;
}
PrivateEvent parse_private_event(std::string_view json){
    PrivateEvent event;
    const auto type=str(json,"e");
    if(type=="ACCOUNT_CONFIG_UPDATE"||type=="MARGIN_CALL"||type=="STRATEGY_UPDATE"||
       type=="GRID_UPDATE"||type=="ALGO_UPDATE"||type=="CONDITIONAL_ORDER_TRIGGER_REJECT")
        event.event_type=type;
    else if(type!="listenKeyExpired"&&type!="TRADE_LITE"&&type!="ACCOUNT_UPDATE"&&
            type!="ORDER_TRADE_UPDATE")event.event_type="UNKNOWN";
    if(type=="listenKeyExpired"){event.kind=PrivateEventKind::ListenKeyExpired;return event;}
    if(type=="TRADE_LITE"){
        event.kind=PrivateEventKind::TradeLite;
        event.transaction_ms=json_i64(field(json,"T"));
        event.order.symbol=str(json,"s");
        event.order.client_id=str(json,"c");
        event.order.last_fill_atoms=atoms(json,"l");
        return event;
    }
    if(type=="ACCOUNT_UPDATE"){
        event.kind=PrivateEventKind::Account;
        event.transaction_ms=json_i64(field(json,"T"));
        event.account_reason=str(field(json,"a"),"m");return event;
    }
    if(type!="ORDER_TRADE_UPDATE")return event;
    event.kind=PrivateEventKind::Order;
    event.transaction_ms=json_i64(field(json,"T"));
    const auto o=field(json,"o");
    auto& u=event.order;
    u.symbol=str(o,"s");u.client_id=str(o,"c");
    u.status=str(o,"X");u.execution_type=str(o,"x");u.side=str(o,"S");
    u.quantity_atoms=atoms(o,"q");u.executed_atoms=atoms(o,"z");
    u.last_fill_atoms=atoms(o,"l");u.price_atoms=atoms(o,"p");
    u.last_price_atoms=atoms(o,"L");u.fee_atoms=optional_atoms(o,"n");
    u.realized_atoms=optional_atoms(o,"rp");u.reduce_only=json_bool(field(o,"R"));
    u.transaction_ms=event.transaction_ms;
    u.trade_id=json_i64(field(o,"t"));
    return event;
}
} // namespace bem
