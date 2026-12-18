#include "bem/binance_rest.hpp"
#include "bem/json.hpp"
#include "bem/live_ledger.hpp"
#include "bem/live_risk.hpp"
#include "bem/pending_reconcile.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
std::string checked(const bem::HttpResponse& r,const char* operation){
    if(r.status!=200)throw std::runtime_error(std::string(operation)+" HTTP "+std::to_string(r.status));
    return r.body;
}
}
int main(int argc,char** argv){
    if(argc!=2||std::string_view(argv[1])!="--confirm-local-reconcile"){
        std::cerr<<"usage: bem_reconcile_pending --confirm-local-reconcile\n";return 64;
    }
    try{
        std::ifstream file("configs/production.risk.json",std::ios::binary);
        if(!file)throw std::runtime_error("risk configuration unavailable");
        const std::string config(std::istreambuf_iterator<char>{file},{});
        const auto limits=bem::parse_live_risk_limits(config);
        if(!limits.enabled||limits.symbols.size()!=1)
            throw std::runtime_error("single live symbol required");
        const auto symbol=limits.symbols.front();
        bem::LiveLedger ledger("state/production.live.json",limits);
        bem::BinanceRest rest(bem::load_binance_credentials("configs/secrets.production.local.json"));
        rest.sync_time();
        const auto mode=checked(rest.position_mode(),"position mode");
        const auto account=checked(rest.account(),"account");
        if(bem::json_bool(bem::json_member(mode,"dualSidePosition"))||
           bem::json_bool(bem::json_member(account,"multiAssetsMargin"))||
           !bem::json_bool(bem::json_member(account,"canTrade")))
            throw std::runtime_error("account mode or permission mismatch");
        const auto settings=checked(rest.symbol_config(symbol),"symbol configuration");
        const auto entries=bem::json_array_elements(settings,2);
        if(entries.size()!=1||
           bem::json_string(bem::json_member(entries.front(),"marginType"))!="ISOLATED"||
           bem::json_i64(bem::json_member(entries.front(),"leverage"))>limits.max_leverage)
            throw std::runtime_error("isolated margin or leverage mismatch");
        const auto result=bem::reconcile_one_pending_order(rest,ledger,symbol);
        std::cout<<"pending_reconciled="<<result<<" account=FLAT\n";
        return 0;
    }catch(const std::exception& e){
        std::cerr<<"pending reconciliation failed: "<<e.what()<<'\n';return 2;
    }
}
