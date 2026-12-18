#include "bem/pending_reconcile.hpp"
#include "bem/decimal.hpp"
#include "bem/json.hpp"
#include <chrono>
#include <stdexcept>
#include <thread>

namespace bem {
namespace {
std::string body(const HttpResponse& response,const char* operation){
    if(response.status!=200)throw std::runtime_error(std::string(operation)+" HTTP "+
        std::to_string(response.status));
    return response.body;
}
bool terminal(std::string_view status){
    return status=="FILLED"||status=="CANCELED"||status=="EXPIRED"||
           status=="EXPIRED_IN_MATCH"||status=="REJECTED";
}
void check_flat(BinanceRest& rest){
    const auto orders=body(rest.open_orders(),"open orders");
    if(!json_array_elements(orders,4096).empty())
        throw std::runtime_error("pending order cannot be resolved with open orders");
    const auto positions=body(rest.positions(),"positions");
    for(const auto row:json_array_elements(positions,4096)){
        const auto quantity=json_member(row,"positionAmt");
        if(quantity.empty()||parse_atoms(json_string(quantity))!=0)
            throw std::runtime_error("pending order cannot be resolved with a position");
    }
}
std::string check_order(BinanceRest& rest,std::string_view symbol,std::string_view id,
                        std::int64_t start_ms,std::int64_t end_ms){
    const auto direct=rest.query_order(symbol,id);
    if(direct.status==200){
        const auto result=json_string(json_member(direct.body,"clientOrderId"));
        if(result!=id)throw std::runtime_error("pending order identity mismatch");
        const auto status=json_string(json_member(direct.body,"status"));
        if(!terminal(status))throw std::runtime_error("pending order remains active");
        return "terminal";
    }
    if((direct.status!=400&&direct.status!=404)||binance_error_code(direct)!=-2013)
        throw std::runtime_error("pending order query unresolved HTTP "+
            std::to_string(direct.status));
    const auto history=body(rest.all_orders(symbol,start_ms,end_ms),"order history");
    const auto entries=json_array_elements(history,1000);
    if(entries.size()>=1000)throw std::runtime_error("order history page is full");
    for(const auto row:entries){
        if(json_string(json_member(row,"clientOrderId"))!=id)continue;
        if(!terminal(json_string(json_member(row,"status"))))
            throw std::runtime_error("pending historical order remains active");
        return "terminal";
    }
    return "absent";
}
}
std::string reconcile_one_pending_order(BinanceRest& rest,LiveLedger& ledger,
    std::string_view symbol,std::chrono::milliseconds interval){
    if(interval.count()<0)throw std::invalid_argument("invalid reconciliation interval");
    const auto& pending=ledger.pending_orders();
    if(pending.size()!=1)throw std::runtime_error("exactly one pending order required");
    const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if(ledger.utc_day()!=now/86'400'000)
        throw std::runtime_error("pending order is not from current UTC loss day");
    const auto id=pending.front();
    std::string result;
    for(int round=0;round<2;++round){
        const auto observed=check_order(rest,symbol,id,ledger.utc_day()*86'400'000,now);
        check_flat(rest);
        if(round==0){result=observed;std::this_thread::sleep_for(interval);}
        else if(observed!=result)throw std::runtime_error("pending order status changed during reconciliation");
    }
    ledger.resolve_order(id);
    return result;
}
}
