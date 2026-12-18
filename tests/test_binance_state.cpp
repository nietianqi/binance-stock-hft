#include "bem/binance_state.hpp"
#include "bem/decimal.hpp"
#include <cassert>
#include <stdexcept>

using namespace bem;
int main(){
    const auto a=parse_binance_account(
        R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"124.5","totalUnrealizedProfit":"-0.5","availableBalance":"110"})",
        R"({"dualSidePosition":false})",
        R"([{"symbol":"NVDAUSDT","positionSide":"BOTH","positionAmt":"0.10","markPrice":"250","notional":"25","entryPrice":"252","unRealizedProfit":"-0.2","marginType":"isolated"}])",
        R"([{"symbol":"NVDAUSDT","clientOrderId":"bem_1","side":"BUY","price":"250","origQty":"0.1","executedQty":"0","reduceOnly":false}])");
    assert(a.can_trade&&a.single_asset&&a.one_way&&a.wallet_atoms==12450000000LL);
    assert(a.open_orders==1&&a.positions.size()==1&&a.positions[0].isolated);
    assert(a.positions[0].quantity_atoms==10'000'000);
    const auto flat=parse_binance_account(
        R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"124","totalUnrealizedProfit":"0","availableBalance":"124"})",
        R"({"dualSidePosition":false})",
        R"([{"symbol":"NVDAUSDT","positionSide":"BOTH","positionAmt":"0"}])",R"([])");
    assert(flat.positions.empty());
    const auto nonzero_without_margin=parse_binance_account(
        R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"124","totalUnrealizedProfit":"0","availableBalance":"124"})",
        R"({"dualSidePosition":false})",
        R"([{"symbol":"NVDAUSDT","positionSide":"BOTH","positionAmt":"0.1","markPrice":"225","notional":"22.5","entryPrice":"225","unRealizedProfit":"0"}])",R"([])");
    assert(nonzero_without_margin.positions.size()==1&&!nonzero_without_margin.positions[0].isolated);
    const auto high_precision=parse_binance_account(
        R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"124.0000000000000000","totalUnrealizedProfit":"-0.0000000012345678","availableBalance":"123.0000000099999999"})",
        R"({"dualSidePosition":false})",
        R"([{"symbol":"NVDAUSDT","positionSide":"BOTH","positionAmt":"0.3300000000000000","markPrice":"225.1234567891234567","notional":"74.2907407404100000","entryPrice":"225.5500000000000000","unRealizedProfit":"-0.0000000012345678"}])",R"([])");
    assert(high_precision.wallet_atoms==124*kAtomScale&&high_precision.available_atoms==123*kAtomScale);
    assert(high_precision.unrealized_atoms==-1&&high_precision.positions[0].quantity_atoms==33'000'000);
    const auto order=parse_private_event(
        R"({"e":"ORDER_TRADE_UPDATE","T":1000,"o":{"s":"NVDAUSDT","c":"bem_1","X":"PARTIALLY_FILLED","x":"TRADE","S":"BUY","q":"0.10","z":"0.04","l":"0.04","p":"250","L":"249.9","n":"0.004","rp":"0","R":false,"t":321}})");
    assert(order.kind==PrivateEventKind::Order&&order.order.client_id=="bem_1" &&
           order.order.executed_atoms==4'000'000&&order.order.fee_atoms==400'000);
    const auto account=parse_private_event(R"({"e":"ACCOUNT_UPDATE","T":1001,"a":{"m":"ORDER"}})");
    assert(account.kind==PrivateEventKind::Account&&account.transaction_ms==1001);
    const auto expired=parse_private_event(R"({"e":"listenKeyExpired","E":1002})");
    assert(expired.kind==PrivateEventKind::ListenKeyExpired);
    const auto fast_trade=parse_private_event(R"({"e":"TRADE_LITE","T":1003,"s":"NVDAUSDT","c":"bem_1","l":"0.04"})");
    assert(fast_trade.kind==PrivateEventKind::TradeLite&&fast_trade.transaction_ms==1003&&
           fast_trade.order.client_id=="bem_1"&&fast_trade.order.last_fill_atoms==4'000'000);
    bool rejected=false;
    try{(void)parse_binance_account(R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"1","totalUnrealizedProfit":"0","availableBalance":"1"})",
        R"({"dualSidePosition":true})",
        R"([{"symbol":"NVDAUSDT","positionSide":"LONG","positionAmt":"1","markPrice":"1","notional":"1","entryPrice":"1","unRealizedProfit":"0","marginType":"isolated"}])",R"([])");}
    catch(const std::runtime_error&){rejected=true;}
    assert(rejected);
}
