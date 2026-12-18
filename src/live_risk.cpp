#include "bem/live_risk.hpp"
#include "bem/json.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace bem {
namespace {
std::string_view required(std::string_view o, std::string_view key) {
    const auto value=json_member(o,key);
    if(value.empty())throw std::invalid_argument("missing risk field: "+std::string(key));
    return value;
}
std::int64_t usdt(std::string_view object,std::string_view field) {
    const auto n=json_i64(required(object,field));
    if(n<=0 || n>100'000'000)throw std::invalid_argument("invalid risk limit: "+std::string(field));
    return n*kAtomScale;
}
bool has(const std::vector<std::string>& values,std::string_view needle) {
    return std::find(values.begin(),values.end(),needle)!=values.end();
}
}
LiveRiskLimits parse_live_risk_limits(std::string_view json) {
    LiveRiskLimits r;
    const auto status=json_string(required(json,"status"));
    if(status!="specification_only_no_live_adapter" && status!="live_enabled")
        throw std::invalid_argument("unknown live risk status");
    r.enabled=status=="live_enabled";
    if(json_string(required(json,"venue"))!="binance_usdm_live" ||
       json_string(required(json,"margin_mode_required"))!="ISOLATED" ||
       json_string(required(json,"position_mode_required"))!="ONE_WAY" ||
       json_string(required(json,"settlement_asset"))!="USDT" ||
       !json_bool(required(json,"maker_only_open")) ||
       !json_bool(required(json,"maker_only_close")) ||
       !json_bool(required(json,"requires_private_order_and_account_reconciliation")) ||
       json_string(required(json,"actual_fee_source"))!="GET /fapi/v1/commissionRate")
        throw std::invalid_argument("unsupported live risk configuration");
    (void)json_bool(required(json,"requires_positive_out_of_sample_net_edge"));
    r.symbols=json_string_array(required(json,"symbol_allowlist"));
    if(r.symbols.empty())throw std::invalid_argument("empty symbol allowlist");
    for(const auto& symbol:r.symbols){
        if(symbol.empty() || !std::all_of(symbol.begin(),symbol.end(),[](unsigned char c){
            return (c>='A'&&c<='Z') || (c>='0'&&c<='9');
        }))throw std::invalid_argument("invalid symbol allowlist");
    }
    const auto exits=json_string_array(required(json,"taker_exit_reasons"));
    if(!exits.empty())throw std::invalid_argument("taker exits disabled by maker-only policy");
    r.max_order_atoms=usdt(json,"max_order_notional_usdt");
    const auto target_order=json_i64_array(required(json,"target_order_notional_usdt"));
    r.max_symbol_atoms=usdt(json,"max_symbol_notional_usdt");
    r.max_account_atoms=usdt(json,"max_account_notional_usdt");
    r.warning_loss_atoms=usdt(json,"daily_warning_loss_usdt");
    r.stop_new_loss_atoms=usdt(json,"daily_stop_new_loss_usdt");
    r.hard_daily_loss_atoms=usdt(json,"daily_hard_loss_usdt");
    r.hard_cumulative_loss_atoms=usdt(json,"cumulative_hard_loss_usdt");
    r.max_leverage=json_i64(required(json,"max_leverage"));
    const auto target=json_i64(required(json,"target_leverage"));
    if(target_order.size()!=2 || target_order[0]<=0 || target_order[0]>target_order[1] ||
       target_order[1]>r.max_order_atoms/kAtomScale ||
       r.max_order_atoms>r.max_symbol_atoms || r.max_symbol_atoms>r.max_account_atoms ||
       r.warning_loss_atoms>=r.stop_new_loss_atoms || r.stop_new_loss_atoms>=r.hard_daily_loss_atoms ||
       r.max_leverage<1 || target<1 || target>r.max_leverage)
        throw std::invalid_argument("inconsistent live risk limits");
    return r;
}
LiveRiskDecision check_live_order(const LiveRiskLimits& limits,const LiveAccountView& a,
                                  const LiveOrderProposal& o) {
    LiveRiskDecision d;
    const auto reject=[&](std::string_view reason){d.reason=reason;return d;};
    if(!limits.enabled)return reject("live trading disabled by risk configuration");
    if(!has(limits.symbols,o.symbol))return reject("symbol outside allowlist");
    if(!a.reconciled || !a.fresh || !a.private_stream_healthy || a.unknown_orders ||
       !a.loss_baseline_known)return reject("private account or order state unknown");
    if(!a.isolated || !a.one_way || !a.usdt_settled || a.leverage<=0 ||
       a.leverage>limits.max_leverage)return reject("account mode or leverage mismatch");
    if(a.daily_loss_atoms<0 || a.cumulative_loss_atoms<0 ||
       a.symbol_worst_notional_atoms<0 || a.account_worst_notional_atoms<0 ||
       a.affordable_additional_notional_atoms<0 ||
       a.account_worst_notional_atoms<a.symbol_worst_notional_atoms ||
       a.position_qty_atoms==std::numeric_limits<std::int64_t>::min())
        return reject("invalid account risk snapshot");
    d.warning=a.daily_loss_atoms>=limits.warning_loss_atoms;
    d.cancel_all=a.hard_stop_latched || a.cumulative_stop_latched ||
                 a.daily_loss_atoms>=limits.hard_daily_loss_atoms ||
                 a.cumulative_loss_atoms>=limits.hard_cumulative_loss_atoms;
    d.stop_new=d.cancel_all || a.daily_loss_atoms>=limits.stop_new_loss_atoms;
    if(o.qty_atoms<=0 || o.price_atoms<=0)return reject("invalid order quantity or price");
    if(o.taker)return reject("taker exits disabled by maker-only policy");
    if(o.reduce_only){
        if(a.position_qty_atoms==0 ||
           (a.position_qty_atoms>0)==o.buy ||
           (a.position_qty_atoms>0?a.position_qty_atoms:-a.position_qty_atoms)<o.qty_atoms)
            return reject("reduce-only order exceeds known opposite position");
    }else{
        if(o.exit_reason!=LiveExitReason::None)return reject("exit reason on opening order");
        if(d.stop_new)return reject("loss limit stops new exposure");
        if(!a.actual_fees_known || !a.market_ready)return reject("fees or market state unavailable");
        if(compare_products(o.price_atoms,o.qty_atoms,limits.max_order_atoms,kAtomScale)>0)
            return reject("single-order notional limit");
        if(a.symbol_worst_notional_atoms>limits.max_symbol_atoms ||
           compare_products(o.price_atoms,o.qty_atoms,
                            limits.max_symbol_atoms-a.symbol_worst_notional_atoms,kAtomScale)>0)
            return reject("symbol worst-case notional limit");
        if(a.account_worst_notional_atoms>limits.max_account_atoms ||
           compare_products(o.price_atoms,o.qty_atoms,
                            limits.max_account_atoms-a.account_worst_notional_atoms,kAtomScale)>0)
            return reject("account worst-case notional limit");
        if(compare_products(o.price_atoms,o.qty_atoms,
                            a.affordable_additional_notional_atoms,kAtomScale)>0)
            return reject("insufficient reserved margin capacity");
    }
    d.allow=true;
    return d;
}
} // namespace bem
