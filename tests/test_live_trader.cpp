#include "bem/live_trader.hpp"
#include "bem/live_symbols.hpp"
#include "bem/engine.hpp"
#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <thread>

using namespace bem;
int main(){
    const std::vector<std::string> watchlist{"NVDAUSDT","CRCLUSDT","RKLBUSDT","CRWVUSDT"};
    assert(select_live_symbol(watchlist,R"([{"symbol":"NVDAUSDT","positionAmt":"0"}])",
        "[]",1)=="CRCLUSDT");
    assert(select_live_symbol(watchlist,R"([{"symbol":"NVDAUSDT","positionAmt":"0.33"}])",
        R"([{"symbol":"NVDAUSDT"}])",2)=="NVDAUSDT");
    bool rejected_orphan=false;
    try{(void)select_live_symbol(watchlist,"[]",R"([{"symbol":"CRCLUSDT"}])",0);}
    catch(const std::runtime_error&){rejected_orphan=true;}
    assert(rejected_orphan);
    bool rejected_other=false;
    try{(void)select_live_symbol(watchlist,R"([{"symbol":"TSLAUSDT","positionAmt":"1"}])","[]",0);}
    catch(const std::runtime_error&){rejected_other=true;}
    assert(rejected_other);
    const auto path=(std::filesystem::temp_directory_path()/"bem_live_trader_test.json").string();
    std::filesystem::remove(path);
    std::atomic<bool> loss{false};
    std::atomic<int> new_orders{0},cancel_all{0},mode_reads{0},symbol_reads{0};
    auto transport=[&](const HttpRequest& r)->HttpResponse{
        const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if(r.path=="/fapi/v1/time")return {200,"{\"serverTime\":"+std::to_string(now)+"}"};
        if(r.path=="/fapi/v1/listenKey")return {200,R"({"listenKey":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"})"};
        if(r.path.find("/fapi/v2/account?")==0)
            return {200,std::string(R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":")")+
                (loss?"70":"124")+R"(","totalUnrealizedProfit":"0","availableBalance":"100"})"};
        if(r.path.find("/fapi/v1/positionSide/dual?")==0){++mode_reads;return {200,R"({"dualSidePosition":false})"};}
        if(r.path.find("/fapi/v3/positionRisk?")==0)return {200,"[]"};
        if(r.path.find("/fapi/v1/openOrders?")==0)return {200,"[]"};
        if(r.path.find("/fapi/v1/symbolConfig?")==0){
            ++symbol_reads;return {200,R"([{"symbol":"NVDAUSDT","marginType":"ISOLATED","leverage":5}])"};}
        if(r.path.find("/fapi/v1/commissionRate?")==0)
            return {200,R"({"makerCommissionRate":"0","takerCommissionRate":"0.0004"})"};
        if(r.path.find("/fapi/v1/income?")==0)return {200,"[]"};
        if(r.path.find("/fapi/v1/allOpenOrders?")==0){++cancel_all;return {200,"{}"};}
        if(r.method=="POST"&&r.path=="/fapi/v1/countdownCancelAll")return {200,"{}"};
        if(r.method=="POST"&&r.path=="/fapi/v1/order"){++new_orders;return {500,""};}
        throw std::runtime_error("unexpected fake request");
    };
    auto private_stream=[](std::string_view,std::string_view,std::stop_token stop,
                           const std::function<void(std::string_view)>&,
                           const WebSocketOptions& options,WebSocketStats*){
        options.on_connected();
        while(!stop.stop_requested())std::this_thread::sleep_for(std::chrono::milliseconds(10));
    };
    LiveRiskLimits limits;
    limits.enabled=true;limits.symbols=watchlist;limits.max_order_atoms=100*kAtomScale;
    limits.max_symbol_atoms=500*kAtomScale;limits.max_account_atoms=1000*kAtomScale;
    limits.warning_loss_atoms=20*kAtomScale;limits.stop_new_loss_atoms=30*kAtomScale;
    limits.hard_daily_loss_atoms=50*kAtomScale;limits.hard_cumulative_loss_atoms=200*kAtomScale;
    limits.max_leverage=5;
    Grid grid{1'000'000,1'000'000,1'000'000,5*kAtomScale};
    TouchQuoterConfig strategy;
    strategy.qty_steps=30;strategy.max_abs_position_steps=200;
    strategy.min_net_exit_bps=1;
    strategy.live_managed_opening_orders=true;
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},transport),limits,
                          "NVDAUSDT",grid,strategy,path,private_stream);
        trader.start();
        assert(!trader.faulted());
        assert(trader.flat_for_rotation());
        loss=true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        trader.pump();
        assert(trader.faulted());
        assert(new_orders==0&&cancel_all==0);
        assert(mode_reads==1&&symbol_reads==1); // a one-second account poll must reuse config
    }
    loss=false;
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},transport),limits,
                          "NVDAUSDT",grid,strategy,path,private_stream);
        bool blocked=false;
        try{trader.start();}catch(const std::runtime_error&){blocked=true;}
        assert(blocked&&new_orders==0);
    }
    std::filesystem::remove(path);
    // A carried NVDA position and exit must not prevent CRCL from opening.
    const auto multi_path=(std::filesystem::temp_directory_path()/"bem_live_multi_test.json").string();
    std::filesystem::remove(multi_path);
    std::string crcl_order_id;
    int crcl_posts=0,nvda_cancels=0,income_calls=0;
    auto multi_transport=[&](const HttpRequest& r)->HttpResponse{
        const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if(r.path=="/fapi/v1/time")return {200,"{\"serverTime\":"+std::to_string(now)+"}"};
        if(r.path=="/fapi/v1/listenKey")
            return {200,R"({"listenKey":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"})"};
        if(r.path.find("/fapi/v2/account?")==0)
            return {200,R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"124","totalUnrealizedProfit":"0","availableBalance":"100"})"};
        if(r.path.find("/fapi/v1/positionSide/dual?")==0)
            return {200,R"({"dualSidePosition":false})"};
        if(r.path.find("/fapi/v3/positionRisk?")==0)
            return {200,R"([{"symbol":"NVDAUSDT","positionSide":"BOTH","positionAmt":"0.33","markPrice":"225","notional":"74.25","entryPrice":"225","unRealizedProfit":"0"}])"};
        if(r.path.find("/fapi/v1/openOrders?")==0){
            const auto nvda=R"({"symbol":"NVDAUSDT","clientOrderId":"bem_old_exit","side":"SELL","price":"225.05","origQty":"0.33","executedQty":"0","reduceOnly":true,"timeInForce":"GTX"})";
            const auto crcl=crcl_order_id.empty()?std::string{}:
                std::string(R"({"symbol":"CRCLUSDT","clientOrderId":")")+crcl_order_id+
                R"(","side":"BUY","price":"180","origQty":"0.3","executedQty":"0","reduceOnly":false,"timeInForce":"GTX"})";
            if(r.path.find("symbol=NVDAUSDT")!=std::string::npos)return {200,"["+std::string(nvda)+"]"};
            if(r.path.find("symbol=CRCLUSDT")!=std::string::npos)
                return {200,crcl.empty()?"[]":"["+crcl+"]"};
            return {200,"["+std::string(nvda)+(crcl.empty()?"":","+crcl)+"]"};
        }
        if(r.path.find("/fapi/v1/symbolConfig?")==0)
            return {200,std::string(R"([{"symbol":")")+
                (r.path.find("CRCLUSDT")!=std::string::npos?"CRCLUSDT":"NVDAUSDT")+
                R"(","marginType":"ISOLATED","leverage":5}])"};
        if(r.path.find("/fapi/v1/commissionRate?")==0)
            return {200,R"({"makerCommissionRate":"0","takerCommissionRate":"0.0004"})"};
        if(r.path.find("/fapi/v1/income?")==0){++income_calls;return {200,"[]"};}
        if(r.path.find("/fapi/v1/ticker/bookTicker?symbol=NVDAUSDT")==0)
            return {200,R"({"bidPrice":"225.00","askPrice":"225.01"})"};
        if(r.method=="POST"&&r.path=="/fapi/v1/countdownCancelAll")return {200,"{}"};
        if(r.method=="POST"&&r.path=="/fapi/v1/order"){
            ++crcl_posts;
            assert(r.body.find("symbol=CRCLUSDT")!=std::string::npos);
            const auto at=r.body.find("newClientOrderId=");
            assert(at!=std::string::npos);
            const auto begin=at+17;
            crcl_order_id=r.body.substr(begin,r.body.find('&',begin)-begin);
            return {200,"{\"clientOrderId\":\""+crcl_order_id+"\"}"};
        }
        if(r.method=="DELETE"&&r.path.find("symbol=NVDAUSDT")!=std::string::npos){
            ++nvda_cancels;return {200,"{}"};
        }
        throw std::runtime_error("unexpected multi-symbol fake request: "+r.path);
    };
    {
        auto shared=std::make_shared<LiveLedger>(multi_path,limits);
        auto income_cache=std::make_shared<LiveIncomeCache>();
        auto order_budget=std::make_shared<LiveOrderBudget>();
        auto multi_strategy=strategy;multi_strategy.min_net_exit_bps=2;
        const auto day=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()/86'400'000;
        shared->establish_day(day,true,0);
        LiveTrader nvda(BinanceRest({"fake-key","fake-secret"},multi_transport),limits,
                        "NVDAUSDT",grid,multi_strategy,multi_path,private_stream,shared,true,
                        income_cache,order_budget);
        nvda.start();
        LiveTrader crcl(BinanceRest({"fake-key","fake-secret"},multi_transport),limits,
                        "CRCLUSDT",grid,multi_strategy,multi_path,private_stream,shared,true,
                        income_cache,order_budget);
        crcl.start();
        assert(!nvda.faulted()&&!crcl.faulted()&&income_calls==1);
        EngineConfig engine_config;engine_config.stabilize_ns=0;
        InstrumentRules crcl_rules;crcl_rules.symbol="CRCLUSDT";crcl_rules.grid=grid;
        MarketEngine crcl_market(crcl_rules,engine_config);
        const auto mono=std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        crcl_market.on_depth(DepthDelta{1,2,0,0,mono,0,{{18000,100}},{{18002,100}}});
        assert(crcl_market.on_snapshot(DepthSnapshot{1,{{18000,100}},{{18002,100}}},mono)==BridgeStatus::Synced);
        crcl_market.on_mark_price(MarkPrice{18000*grid.tick_atoms,0,0,0,0,mono});
        crcl_market.on_liveness(Stream::Market,mono);
        for(int i=0;i<2;++i)
            order_budget->opening_attempts["CRCLUSDT"].push_back(std::chrono::steady_clock::now());
        assert(order_budget->opening_attempts["NVDAUSDT"].empty());
        crcl.on_market(crcl_market,mono);
        crcl.pump();
        assert(!crcl.faulted()&&crcl_posts==0);
        order_budget->opening_attempts["CRCLUSDT"].clear();
        for(int i=0;i<2;++i)
            order_budget->opening_attempts["NVDAUSDT"].push_back(std::chrono::steady_clock::now());
        crcl.on_market(crcl_market,mono);
        crcl.pump();
        assert(!crcl.faulted()&&crcl_posts==1&&nvda_cancels==0);
        assert(shared->pending_orders().empty());
    }
    std::filesystem::remove(multi_path);
    const auto order_path=(std::filesystem::temp_directory_path()/"bem_live_order_test.json").string();
    std::filesystem::remove(order_path);
    std::string open_id;
    int submissions=0;
    bool fail_post=false;
    bool gtx_reject=false;
    bool query_terminal=false;
    int cancel_query_delays=0;
    int open_snapshot_lag=0;
    auto order_transport=[&](const HttpRequest& r)->HttpResponse{
        const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if(r.path=="/fapi/v1/time")return {200,"{\"serverTime\":"+std::to_string(now)+"}"};
        if(r.path=="/fapi/v1/listenKey")return {200,R"({"listenKey":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"})"};
        if(r.path.find("/fapi/v2/account?")==0)
            return {200,R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"124","totalUnrealizedProfit":"0","availableBalance":"100"})"};
        if(r.path.find("/fapi/v1/positionSide/dual?")==0)return {200,R"({"dualSidePosition":false})"};
        if(r.path.find("/fapi/v3/positionRisk?")==0)return {200,"[]"};
        if(r.path.find("/fapi/v1/openOrders?")==0){
            if(open_id.empty())return {200,"[]"};
            if(open_snapshot_lag>0){--open_snapshot_lag;return {200,"[]"};}
            return {200,std::string(R"([{"symbol":"NVDAUSDT","clientOrderId":")")+open_id+
                R"(","side":"BUY","price":"180","origQty":"0.3","executedQty":"0","reduceOnly":false}])"};
        }
        if(r.path.find("/fapi/v1/symbolConfig?")==0)
            return {200,R"([{"symbol":"NVDAUSDT","marginType":"ISOLATED","leverage":5}])"};
        if(r.path.find("/fapi/v1/commissionRate?")==0)
            return {200,R"({"makerCommissionRate":"0","takerCommissionRate":"0.0004"})"};
        if(r.path.find("/fapi/v1/income?")==0)return {200,"[]"};
        if(r.path.find("/fapi/v1/allOpenOrders?")==0){open_id.clear();return {200,"{}"};}
        if(r.path.find("/fapi/v1/allOrders?")==0)return {200,"[]"};
        if(r.method=="DELETE"&&r.path.find("/fapi/v1/order?")==0){
            open_id.clear();return {400,"{}"}; // filled before cancel reached the venue
        }
        if(r.method=="POST"&&r.path=="/fapi/v1/countdownCancelAll")return {200,"{}"};
        if(r.method=="POST"&&r.path=="/fapi/v1/order"){
            ++submissions;
            if(fail_post)throw std::runtime_error("ambiguous send timeout");
            if(gtx_reject)return {400,R"({"code":-5022,"msg":"Post Only order rejected"})"};
            const auto at=r.body.find("newClientOrderId=");
            assert(at!=std::string::npos);
            const auto begin=at+17;
            open_id=r.body.substr(begin,r.body.find('&',begin)-begin);
            if(submissions==1)open_snapshot_lag=2;
            return {200,"{\"clientOrderId\":\""+open_id+"\"}"};
        }
        if(r.path.find("/fapi/v1/order?")==0){
            if(cancel_query_delays>0){--cancel_query_delays;return {400,"{}"};}
            const auto id_at=r.path.find("origClientOrderId=");
            assert(id_at!=std::string::npos);
            const auto id_begin=id_at+18;
            const auto queried_id=r.path.substr(id_begin,r.path.find('&',id_begin)-id_begin);
            return {200,std::string(R"({"symbol":"NVDAUSDT","clientOrderId":")")+queried_id+
                R"(","side":"BUY","price":"180","origQty":"0.3","executedQty":"0","reduceOnly":false,"status":")"+
                (query_terminal?"CANCELED":"NEW")+"\"}"};
        }
        throw std::runtime_error("unexpected fake order request");
    };
    EngineConfig engine_config;engine_config.stabilize_ns=0;
    InstrumentRules rules;rules.symbol="NVDAUSDT";rules.grid=grid;
    MarketEngine market(rules,engine_config);
    const auto mono=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    market.on_depth(DepthDelta{1,2,0,0,mono,0,{{18000,100}},{{18002,100}}});
    assert(market.on_snapshot(DepthSnapshot{1,{{18000,100}},{{18002,100}}},mono)==BridgeStatus::Synced);
    market.on_mark_price(MarkPrice{18000*grid.tick_atoms,0,0,0,0,mono});
    market.on_liveness(Stream::Market,mono);
    assert(market.health(mono).state==RunState::Ready);
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},order_transport),limits,
                          "NVDAUSDT",grid,strategy,order_path,private_stream);
        trader.start();
        trader.on_market(market,mono);
        trader.pump();
        assert(submissions==1&&trader.orders_sent()==1);
        assert(!trader.flat_for_rotation());
        assert(!trader.faulted());
        query_terminal=true;
        cancel_query_delays=2;
        trader.request_rotation();
        trader.pump();
        assert(!trader.faulted()&&open_id.empty()&&trader.flat_for_rotation());
    }
    assert(open_id.empty());
    std::filesystem::remove(order_path);
    query_terminal=false;
    const auto ambiguous_path=(std::filesystem::temp_directory_path()/"bem_live_ambiguous_test.json").string();
    std::filesystem::remove(ambiguous_path);
    fail_post=false;gtx_reject=true;
    const auto rejected_path=(std::filesystem::temp_directory_path()/"bem_live_gtx_reject_test.json").string();
    std::filesystem::remove(rejected_path);
    const auto newest=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    MarketEngine fresh_market(rules,engine_config);
    fresh_market.on_depth(DepthDelta{1,2,0,0,newest,0,{{18000,100}},{{18002,100}}});
    assert(fresh_market.on_snapshot(DepthSnapshot{1,{{18000,100}},{{18002,100}}},newest)==BridgeStatus::Synced);
    fresh_market.on_mark_price(MarkPrice{18000*grid.tick_atoms,0,0,0,0,newest});
    fresh_market.on_liveness(Stream::Market,newest);
    assert(fresh_market.health(newest).state==RunState::Ready);
    TouchQuoter probe(strategy);std::vector<OrderIntent> probe_intents;
    probe.on_market(StrategyContext{fresh_market,fresh_market.health(newest),newest,0,{nullptr,nullptr},0},probe_intents);
    assert(!probe_intents.empty());
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},order_transport),limits,
                          "NVDAUSDT",grid,strategy,rejected_path,private_stream);
        trader.start();trader.on_market(fresh_market,newest);trader.pump();
        assert(submissions==2&&!trader.faulted()&&trader.orders_sent()==0);
    }
    {
        LiveLedger ledger(rejected_path,limits);
        assert(!ledger.unknown_orders()); // Explicit GTX rejection cannot block the next start.
    }
    std::filesystem::remove(rejected_path);
    gtx_reject=false;
    fail_post=true;
    const auto later=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    MarketEngine ambiguous_market(rules,engine_config);
    ambiguous_market.on_depth(DepthDelta{1,2,0,0,later,0,{{18000,100}},{{18002,100}}});
    assert(ambiguous_market.on_snapshot(DepthSnapshot{1,{{18000,100}},{{18002,100}}},later)==BridgeStatus::Synced);
    ambiguous_market.on_mark_price(MarkPrice{18000*grid.tick_atoms,0,0,0,0,later});
    ambiguous_market.on_liveness(Stream::Market,later);
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},order_transport),limits,
                          "NVDAUSDT",grid,strategy,ambiguous_path,private_stream);
        trader.start();
        trader.on_market(ambiguous_market,later);
        trader.pump();
        assert(trader.faulted());
        assert(submissions==3); // exactly one send for the ambiguous order
    }
    {
        LiveLedger ledger(ambiguous_path,limits);
        assert(ledger.unknown_orders()); // restart cannot silently retry or rearm
    }
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},order_transport),limits,
                          "NVDAUSDT",grid,strategy,ambiguous_path,private_stream);
        bool blocked=false;
        try{trader.start();}catch(const std::runtime_error&){blocked=true;}
        assert(blocked&&submissions==3);
    }
    query_terminal=true;
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},order_transport),limits,
                          "NVDAUSDT",grid,strategy,ambiguous_path,private_stream);
        trader.start();
        assert(!trader.faulted()&&submissions==3);
    }
    {
        LiveLedger ledger(ambiguous_path,limits);
        assert(!ledger.unknown_orders());
    }
    std::filesystem::remove(ambiguous_path);
    const auto timeout_path=(std::filesystem::temp_directory_path()/"bem_live_timeout_test.json").string();
    std::filesystem::remove(timeout_path);
    std::atomic<bool> held{false};
    int resting_exits=0;
    int maker_exit_attempts=0;
    int exit_rejections=1;
    std::string close_id;
    std::string canceled_id;
    std::string exit_price="225.03";
    std::string expected_exit_price="225.03";
    std::string exit_tif="GTX";
    std::string maker_fee="0";
    std::string bid_price="224.99";
    auto timeout_transport=[&](const HttpRequest& r)->HttpResponse{
        const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if(r.path=="/fapi/v1/time")return {200,"{\"serverTime\":"+std::to_string(now)+"}"};
        if(r.path=="/fapi/v1/listenKey")return {200,R"({"listenKey":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"})"};
        if(r.path.find("/fapi/v2/account?")==0)
            return {200,R"({"canTrade":true,"multiAssetsMargin":false,"totalWalletBalance":"124","totalUnrealizedProfit":"0","availableBalance":"100"})"};
        if(r.path.find("/fapi/v1/positionSide/dual?")==0)return {200,R"({"dualSidePosition":false})"};
        if(r.path.find("/fapi/v3/positionRisk?")==0)
            return {200,held?R"([{"symbol":"NVDAUSDT","positionSide":"BOTH","positionAmt":"0.33","markPrice":"225","notional":"74.25","entryPrice":"225","unRealizedProfit":"0","marginType":"isolated"}])":"[]"};
        if(r.path.find("/fapi/v1/openOrders?")==0){
            if(close_id.empty())return {200,"[]"};
            return {200,std::string(R"([{"symbol":"NVDAUSDT","clientOrderId":")")+close_id+
                R"(","side":"SELL","timeInForce":")"+exit_tif+R"(","price":")"+exit_price+
                R"(","origQty":"0.33","executedQty":"0","reduceOnly":true}])"};
        }
        if(r.path.find("/fapi/v1/symbolConfig?")==0)
            return {200,R"([{"symbol":"NVDAUSDT","marginType":"ISOLATED","leverage":5}])"};
        if(r.path.find("/fapi/v1/commissionRate?")==0)
            return {200,std::string(R"({"makerCommissionRate":")")+maker_fee+
                R"(","takerCommissionRate":"0.0004"})"};
        if(r.path.find("/fapi/v1/ticker/bookTicker?")==0)
            return {200,std::string(R"({"bidPrice":")")+bid_price+
                R"(","askPrice":"225.10"})"};
        if(r.path.find("/fapi/v1/income?")==0)return {200,"[]"};
        if(r.path.find("/fapi/v1/allOrders?")==0)return {200,"[]"};
        if(r.path.find("/fapi/v1/allOpenOrders?")==0)return {200,"{}"};
        if(r.method=="DELETE"&&r.path.find("/fapi/v1/order?")==0){
            canceled_id=close_id;close_id.clear();return {200,"{}"};
        }
        if(r.method=="GET"&&r.path.find("/fapi/v1/order?")==0)
            return {200,std::string(R"({"symbol":"NVDAUSDT","clientOrderId":")")+
                canceled_id+R"(","status":"CANCELED"})"};
        if(r.method=="POST"&&r.path=="/fapi/v1/countdownCancelAll")return {200,"{}"};
        if(r.method=="POST"&&r.path=="/fapi/v1/order"){
            assert(r.body.find("type=LIMIT")!=std::string::npos&&
                   r.body.find("timeInForce=GTX")!=std::string::npos&&
                   r.body.find("price="+expected_exit_price)!=std::string::npos&&
                   r.body.find("reduceOnly=true")!=std::string::npos);
            ++maker_exit_attempts;
            if(exit_rejections>0){--exit_rejections;return {400,R"({"code":-5022})"};}
            const auto begin=r.body.find("newClientOrderId=")+17;
            close_id=r.body.substr(begin,r.body.find('&',begin)-begin);
            exit_price=expected_exit_price;
            exit_tif="GTX";
            ++resting_exits;
            return {200,"{\"clientOrderId\":\""+close_id+"\"}"};
        }
        throw std::runtime_error("unexpected timeout request");
    };
    {
        auto fast_strategy=strategy;fast_strategy.max_hold_ns=50'000'000;
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},timeout_transport),limits,
                          "NVDAUSDT",grid,fast_strategy,timeout_path,private_stream);
        trader.start();
        held=true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        trader.pump(); // REST arms the exit without waiting for a market callback.
        assert(!trader.faulted()&&resting_exits==1&&maker_exit_attempts==2&&held);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        trader.pump(); // The old hold timer must not sell a losing position.
        assert(!trader.faulted()&&resting_exits==1&&held);
        trader.shutdown(); // Keep the fee-aware resting exit instead of a market sale.
        assert(!trader.faulted()&&resting_exits==1&&held);
    }
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},timeout_transport),limits,
                          "NVDAUSDT",grid,strategy,timeout_path,private_stream);
        trader.start(); // Adopt the prior run's resting exit and manage the carried position.
        assert(!trader.faulted()&&resting_exits==1&&held);
        trader.shutdown();
        assert(!trader.faulted()&&resting_exits==1&&held);
    }
    exit_tif="GTC";
    exit_price="225.12";
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},timeout_transport),limits,
                          "NVDAUSDT",grid,strategy,timeout_path,private_stream);
        trader.start(); // Replace a carried GTC exit even though its price is profitable.
        assert(!trader.faulted()&&resting_exits==2&&exit_price=="225.03"&&exit_tif=="GTX");
        trader.shutdown();
        assert(!trader.faulted()&&resting_exits==2&&held);
    }
    maker_fee="0.0001";
    expected_exit_price="225.07";
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},timeout_transport),limits,
                          "NVDAUSDT",grid,strategy,timeout_path,private_stream);
        trader.start(); // A higher maker fee raises the net profit floor.
        assert(!trader.faulted()&&resting_exits==3&&exit_price=="225.07");
        trader.shutdown();
        assert(!trader.faulted()&&resting_exits==3&&held);
    }
    close_id.clear();
    bid_price="225.08";
    expected_exit_price="225.09";
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},timeout_transport),limits,
                          "NVDAUSDT",grid,strategy,timeout_path,private_stream);
        trader.start(); // Keep GTX above the bid when the market exceeds the profit floor.
        assert(!trader.faulted()&&resting_exits==4&&exit_price=="225.09");
        trader.shutdown();
        assert(!trader.faulted()&&resting_exits==4&&held);
    }
    maker_fee="0";
    bid_price="224.99";
    expected_exit_price="225.05";
    auto two_bps_strategy=strategy;
    two_bps_strategy.min_net_exit_bps=2;
    {
        LiveTrader trader(BinanceRest({"fake-key","fake-secret"},timeout_transport),limits,
                          "NVDAUSDT",grid,two_bps_strategy,timeout_path,private_stream);
        trader.start(); // Improve an old high exit to the two-bps net target when GTX permits.
        assert(!trader.faulted()&&resting_exits==5&&exit_price=="225.05"&&exit_tif=="GTX");
        trader.shutdown();
        assert(!trader.faulted()&&resting_exits==5&&held);
    }
    std::filesystem::remove(timeout_path);
}
