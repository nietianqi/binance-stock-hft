#include "bem/binance_rest.hpp"
#include "bem/live_ledger.hpp"
#include "bem/pending_reconcile.hpp"
#include <cassert>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

using namespace bem;
int main(){
    // RFC 4231 test case 2, SHA-256.
    assert(hmac_sha256_hex("Jefe","what do ya want for nothing?")==
           "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    std::vector<HttpRequest> seen;
    BinanceRest rest({"test-key","test-secret"},[&](const HttpRequest& r){
        seen.push_back(r);return HttpResponse{200,"{\"status\":\"NEW\"}"};
    });
    bool blocked=false;
    try{(void)rest.new_order({"NVDAUSDT","bem_test_1",true,false,true,"0.1","100"});}
    catch(const std::runtime_error&){blocked=true;}
    assert(blocked && seen.empty());
    rest.set_server_offset_ms(0);
    const auto placed=rest.new_order({"NVDAUSDT","bem_test_1",true,false,true,"0.1","100"});
    assert(placed.status==200 && seen.size()==1 && seen[0].method=="POST");
    assert(seen[0].path=="/fapi/v1/order");
    assert(seen[0].body.find("timeInForce=GTX")!=std::string::npos);
    assert(seen[0].body.find("reduceOnly=false")!=std::string::npos);
    assert(seen[0].body.find("newClientOrderId=bem_test_1")!=std::string::npos);
    assert(seen[0].body.find("signature=")!=std::string::npos);
    (void)rest.query_order("NVDAUSDT","bem_test_1");
    assert(seen.size()==2 && seen[1].method=="GET" &&
           seen[1].path.find("origClientOrderId=bem_test_1")!=std::string::npos);
    (void)rest.cancel_order("NVDAUSDT","bem_test_1");
    assert(seen.size()==3 && seen[2].method=="DELETE");
    blocked=false;
    try{(void)rest.new_order({"NVDAUSDT","bem_test_2",true,false,false,"0.1",""});}
    catch(const std::invalid_argument&){blocked=true;}
    assert(blocked && seen.size()==3);
    blocked=false;
    try{(void)rest.new_order({"NVDAUSDT","bem_test_3",false,true,false,"0.1",""});}
    catch(const std::invalid_argument&){blocked=true;}
    assert(blocked&&seen.size()==3);
    (void)rest.new_order({"NVDAUSDT","bem_test_5",false,true,true,"0.1","225.61"});
    assert(seen.size()==4 && seen[3].body.find("type=LIMIT")!=std::string::npos &&
           seen[3].body.find("timeInForce=GTX")!=std::string::npos &&
           seen[3].body.find("reduceOnly=true")!=std::string::npos);
    (void)rest.create_listen_key();
    assert(seen.size()==5 && seen[4].method=="POST" &&
           seen[4].path=="/fapi/v1/listenKey" && seen[4].body.empty());
    (void)rest.countdown_cancel_all("NVDAUSDT",30000);
    assert(seen.size()==6&&seen[5].body.find("countdownTime=30000")!=std::string::npos);
    (void)rest.book_ticker("NVDAUSDT");
    assert(seen.size()==7&&seen[6].method=="GET"&&
           seen[6].path=="/fapi/v1/ticker/bookTicker?symbol=NVDAUSDT"&&
           seen[6].headers.empty());
    int attempts=0;
    BinanceRest failing({"test-key","test-secret"},[&](const HttpRequest&){
        ++attempts;throw std::runtime_error("transport failed");return HttpResponse{};
    });
    failing.set_server_offset_ms(0);
    blocked=false;
    try{(void)failing.new_order({"NVDAUSDT","bem_test_4",true,false,true,"0.1","100"});}
    catch(const std::runtime_error&){blocked=true;}
    assert(blocked && attempts==1); // The caller must query before any new exposure.
    int lookups=0;
    BinanceRest historical({"test-key","test-secret"},[&](const HttpRequest& r){
        ++lookups;
        if(r.path.find("/fapi/v1/order?")==0)return HttpResponse{400,"{}"};
        if(r.path.find("/fapi/v1/allOrders?")==0)
            return HttpResponse{200,R"([{"clientOrderId":"bemclose_1","status":"FILLED"}])"};
        throw std::runtime_error("unexpected history request");
    });
    historical.set_server_offset_ms(0);
    const auto found=historical.find_order("NVDAUSDT","bemclose_1");
    assert(found.status==200&&found.body.find("FILLED")!=std::string::npos&&lookups==2);
    assert(binance_error_code({400,R"({"code":-5022,"msg":"reject"})"})==-5022);
    assert(!binance_error_code({400,"{}"}));
    const auto path=(std::filesystem::temp_directory_path()/"bem_pending_reconcile_test.json").string();
    std::filesystem::remove(path);
    LiveRiskLimits limits;limits.enabled=true;limits.symbols={"NVDAUSDT"};
    limits.hard_daily_loss_atoms=50*kAtomScale;
    limits.hard_cumulative_loss_atoms=200*kAtomScale;
    const auto day=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()/86'400'000;
    int reads=0;
    bool active=false;
    BinanceRest recovery({"test-key","test-secret"},[&](const HttpRequest& r){
        if(r.path.find("/fapi/v1/order?")==0){++reads;
            if(active)return HttpResponse{200,R"({"clientOrderId":"bem_test_8","status":"NEW"})"};
            return HttpResponse{400,R"({"code":-2013,"msg":"Order does not exist"})"};
        }
        if(r.path.find("/fapi/v1/allOrders?")==0){
            assert(r.path.find("startTime=")!=std::string::npos);
            return HttpResponse{200,"[]"};
        }
        if(r.path.find("/fapi/v1/openOrders?")==0)return HttpResponse{200,"[]"};
        if(r.path.find("/fapi/v3/positionRisk?")==0)return HttpResponse{200,"[]"};
        throw std::runtime_error("unexpected recovery request");
    });
    recovery.set_server_offset_ms(0);
    {
        LiveLedger ledger(path,limits);
        ledger.establish_day(day,true,0);
        ledger.begin_order("bem_test_7");
        assert(reconcile_one_pending_order(recovery,ledger,"NVDAUSDT",
                   std::chrono::milliseconds(0))=="absent");
        assert(reads==2&&!ledger.unknown_orders());
        ledger.begin_order("bem_test_8");
        active=true;
        blocked=false;
        try{(void)reconcile_one_pending_order(recovery,ledger,"NVDAUSDT",
                  std::chrono::milliseconds(0));}
        catch(const std::runtime_error&){blocked=true;}
        assert(blocked&&ledger.unknown_orders());
        ledger.resolve_order("bem_test_8");
    }
    std::filesystem::remove(path);
}
