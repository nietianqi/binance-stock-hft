#include "bem/async_recorder.hpp"
#include "bem/book.hpp"
#include "bem/clock.hpp"
#include "bem/decimal.hpp"
#include "bem/engine.hpp"
#include "bem/json.hpp"
#include "bem/latency.hpp"
#include "bem/live_risk.hpp"
#include "bem/paper.hpp"
#include "bem/record.hpp"
#include "bem/spsc.hpp"
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>

namespace {
int assertions=0;
void check(bool condition,const char* message){++assertions;if(!condition)throw std::runtime_error(message);}
template<class F> void fails(F&& f){bool thrown=false;try{f();}catch(const std::exception&){thrown=true;}check(thrown,"expected failure");}
template<class F> void fails_with(F&& f,const char* text){
    std::string what;try{f();}catch(const std::exception& e){what=e.what();}
    check(what.find(text)!=std::string::npos,text);
}
constexpr auto exchange=R"({"symbols":[{"symbol":"BTCUSDT","status":"TRADING","contractType":"PERPETUAL","filters":[]},
{"symbol":"NVDAUSDT","status":"TRADING","contractType":"TRADIFI_PERPETUAL","orderTypes":["LIMIT","MARKET","STOP"],
"timeInForce":["GTC","IOC","FOK","GTX","GTD"],"filters":[
{"filterType":"PRICE_FILTER","minPrice":"0.01000","maxPrice":"20000","tickSize":"0.01000"},
{"minQty":"0.01","filterType":"LOT_SIZE","maxQty":"30000","stepSize":"0.01"},
{"stepSize":"0.01","minQty":"0.01","filterType":"MARKET_LOT_SIZE","maxQty":"3000"},
{"filterType":"MAX_NUM_ORDERS","limit":200},{"filterType":"MIN_NOTIONAL","notional":"5"},
{"multiplierDecimal":"4","multiplierDown":"0.9700","filterType":"PERCENT_PRICE","multiplierUp":"1.0300"},
{"positionControlSide":"NONE","filterType":"POSITION_RISK_CONTROL"}]}]})";
constexpr auto exchange_unknown=R"({"symbols":[{"symbol":"NVDAUSDT","status":"TRADING","contractType":"TRADIFI_PERPETUAL",
"orderTypes":["LIMIT"],"timeInForce":["GTX"],"filters":[{"filterType":"PRICE_FILTER","tickSize":"0.01"},
{"filterType":"LOT_SIZE","stepSize":"0.01","minQty":"0.01"},{"filterType":"NEW_FILTER","limit":1}]}]})";
constexpr auto snapshot=R"({"lastUpdateId":100,"bids":[["180.00","5.00"],["179.99","2.00"]],"asks":[["180.02","4.00"],["180.03","3.00"]]})";
constexpr auto delta1=R"({"e":"depthUpdate","E":1000,"s":"NVDAUSDT","U":99,"u":101,"pu":98,"b":[["180.00","6.00"]],"a":[["180.02","4.00"]]})";
constexpr auto delta2=R"({"e":"depthUpdate","E":1100,"s":"NVDAUSDT","U":102,"u":102,"pu":101,"b":[["179.99","0"]],"a":[["180.02","3.00"]]})";
constexpr auto trade=R"({"e":"aggTrade","E":1200,"s":"NVDAUSDT","a":23,"p":"180.01","q":"0.50","T":1199,"m":false})";
constexpr auto mark180=R"({"e":"markPriceUpdate","E":1100,"s":"NVDAUSDT","p":"180.00000000","i":"180.00","r":"0.00010000","T":2000})";
constexpr bem::EngineConfig kNoWarmup{.stabilize_ns=0};

bem::DepthDelta delta(std::uint64_t first,std::uint64_t last,std::uint64_t previous,std::int64_t ns,
                      std::vector<bem::Level> bids,std::vector<bem::Level> asks){
    bem::DepthDelta d;d.first=first;d.last=last;d.previous=previous;d.exchange_time_ms=1;d.receive_mono_ns=ns;
    d.bids=std::move(bids);d.asks=std::move(asks);return d;
}
bem::AggTrade agg(std::uint64_t id,std::int64_t price,std::int64_t qty,std::int64_t normal,bool buyer_is_maker,std::int64_t ns){
    bem::AggTrade t;t.id=id;t.price_ticks=price;t.qty_steps=qty;t.normal_qty_steps=normal;
    t.exchange_time_ms=1;t.receive_mono_ns=ns;t.buyer_is_maker=buyer_is_maker;return t;
}
bem::DepthSnapshot book_snapshot(std::uint64_t id,std::vector<bem::Level> bids,std::vector<bem::Level> asks){
    bem::DepthSnapshot s;s.last_update_id=id;s.bids=std::move(bids);s.asks=std::move(asks);return s;
}
// Synced at update 102: bid 180.00 x 6.00, asks 180.02 x 3.00 and 180.03 x 3.00; mark 180.00.
std::unique_ptr<bem::MarketEngine> ready_market(bem::EngineConfig config=kNoWarmup,const char* info=exchange){
    auto m=std::make_unique<bem::MarketEngine>(bem::parse_instrument_rules(info,"NVDAUSDT"),config);
    const auto& g=m->grid();
    check(m->on_depth(bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000)),"fixture buffer");
    check(m->on_snapshot(bem::parse_depth_snapshot(snapshot,g))==bem::BridgeStatus::Synced,"fixture bridge");
    check(m->on_depth(bem::parse_depth_delta(delta2,"NVDAUSDT",g,1'100'000'000)),"fixture depth");
    m->on_mark_price(bem::parse_mark_price(mark180,"NVDAUSDT",1'100'000'000));
    return m;
}

void test_decimal(){
    check(bem::parse_atoms("180.02")==18'002'000'000LL,"decimal parse");
    check(bem::format_atoms(18'002'000'000LL)=="180.02","decimal format");
    fails([]{(void)bem::parse_atoms("1e2");});
    fails([]{(void)bem::parse_atoms("0.000000001");});
    const auto grid=bem::parse_exchange_grid(exchange,"NVDAUSDT");
    check(grid.tick_atoms==1'000'000&&grid.step_atoms==1'000'000,"exchange grid");
    check(grid.price_ticks("180.02")==18'002,"price grid");
    fails([&]{(void)grid.price_ticks("180.025");});
    fails([&]{(void)bem::parse_exchange_grid(exchange,"BTCUSDT");});
    constexpr auto max=std::numeric_limits<std::int64_t>::max();
    check(bem::compare_products(3,4,2,6)==0 && bem::compare_products(3,5,2,7)==1,"small products");
    check(bem::compare_products(max,max,max,max)==0 && bem::compare_products(max,max-1,max,max)==-1,"wide products");
    check(bem::compare_products(1LL<<40,1LL<<40,1LL<<50,(1LL<<30)+1)==-1,"products beyond int64");
    fails([]{(void)bem::compare_products(-1,1,1,1);});
}
void test_rules(){
    const auto r=bem::parse_instrument_rules(exchange,"NVDAUSDT");
    check(r.min_price_atoms==1'000'000 && r.max_price_atoms==20000*bem::kAtomScale,"price filter bounds");
    check(r.max_qty_atoms==30000*bem::kAtomScale && r.market_max_qty_atoms==3000*bem::kAtomScale,"lot sizes");
    check(r.percent_up_atoms==103'000'000 && r.percent_down_atoms==97'000'000,"percent price");
    check(r.max_num_orders==200 && r.limit_order && r.post_only_gtx && r.ioc,"order capabilities");
    check(r.grid.min_notional_atoms==5*bem::kAtomScale && r.order_block_reason().empty(),"rules allow orders");
    const auto mark=180*bem::kAtomScale;
    check(r.check_limit_order(true,18000,100,mark,0).empty(),"legal order");
    check(r.check_limit_order(true,25000,2,250*bem::kAtomScale,0).empty(),"notional exactly at minimum");
    check(r.check_limit_order(false,24999,2,250*bem::kAtomScale,0)=="notional below MIN_NOTIONAL","notional below minimum");
    check(r.check_limit_order(true,18540,100,mark,0).empty(),"buy at multiplierUp bound");
    check(r.check_limit_order(true,18541,100,mark,0)=="price above PERCENT_PRICE multiplierUp","buy above bound");
    check(r.check_limit_order(false,17460,100,mark,0).empty(),"sell at multiplierDown bound");
    check(r.check_limit_order(false,17459,100,mark,0)=="price below PERCENT_PRICE multiplierDown","sell below bound");
    check(r.check_limit_order(true,18000,100,0,0)=="mark price unavailable for PERCENT_PRICE","mark required");
    check(r.check_limit_order(true,18000,3'000'001,mark,0)=="quantity above LOT_SIZE maxQty","max quantity");
    check(r.check_limit_order(false,2'000'001,1,mark,0)=="price above PRICE_FILTER maxPrice","max price");
    check(r.check_limit_order(true,18000,100,mark,200)=="MAX_NUM_ORDERS reached","max open orders");
    auto no_gtx=r;no_gtx.post_only_gtx=false;
    check(no_gtx.check_limit_order(true,18000,100,mark,0)=="GTX is not listed in timeInForce","GTX required");
    const auto unknown=bem::parse_instrument_rules(exchange_unknown,"NVDAUSDT");
    check(unknown.order_block_reason()=="unknown exchange filter NEW_FILTER","unknown filter blocks orders");
}
void test_book(){
    const auto g=bem::parse_exchange_grid(exchange,"NVDAUSDT");
    bem::MarketEngine e(bem::parse_instrument_rules(exchange,"NVDAUSDT"),{.stabilize_ns=100'000'000});
    auto d1=bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000);
    check(e.on_depth(d1),"buffer event");
    check(e.health(1'000'000'000).reason=="AWAITING_SNAPSHOT","bootstrap state");
    check(e.on_snapshot(bem::parse_depth_snapshot(snapshot,g))==bem::BridgeStatus::Synced,"snapshot bridge");
    check(e.book().last_update_id()==101,"bridge final ID");
    check(e.health(1'050'000'000).state==bem::RunState::Warmup,"warmup after bridge");
    auto d2=bem::parse_depth_delta(delta2,"NVDAUSDT",g,1'100'000'000);
    check(e.on_depth(d2),"continued depth");
    check(e.book().bids().size()==1,"zero quantity removes level");
    check(e.book().asks()[0].qty_steps==300,"absolute quantity applied");
    auto t=bem::parse_agg_trade(trade,"NVDAUSDT",g,1'100'000'000);
    check(e.on_trade(t),"first trade accepted");
    check(!e.on_trade(t),"duplicate trade ignored");
    e.on_mark_price(bem::parse_mark_price(mark180,"NVDAUSDT",1'100'000'000));
    auto h=e.health(1'200'000'000);
    check(h.state==bem::RunState::Ready,"ready state");
    check(h.features.spread_ticks==2,"spread ticks");
    check(h.features.trade_imbalance_1s>0.99,"aggressor buy");
    // Depth pushes only on change: a quiet book on live streams stays READY.
    e.on_liveness(bem::Stream::Public,4'000'000'000);e.on_liveness(bem::Stream::Market,4'000'000'000);
    check(e.health(4'050'000'000).state==bem::RunState::Ready,"quiet but alive is not stale");
    check(e.health(7'000'000'001).reason=="STALE_PUBLIC_STREAM","silent public stream halts");
    check(e.health(1'099'000'000).reason=="FUTURE_BOOK","book newer than clock");
    check(!e.on_depth(bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'300'000'000)),"old event after bridge rejected");
    check(e.book().error()=="duplicate or out-of-order depth event","old event is not silently dropped");
    e.reconnect();
    check(e.book().state()==bem::DataState::Buffering && e.generation()==1,"reset after reconnect");

    auto gap_engine=ready_market();
    auto gap=delta(103,103,100,1'300'000'000,{},{{18002,100}});
    check(!gap_engine->on_depth(gap),"pu gap detected");
    check(gap_engine->book().state()==bem::DataState::Invalid && gap_engine->book().error()=="pu sequence gap","invalid book latched");
    auto crossed=ready_market();
    check(!crossed->on_depth(delta(103,103,102,1'300'000'000,{{18002,100}},{})) &&
          crossed->book().error()=="empty or crossed order book","crossed book rejected");
    check(crossed->health(1'300'000'000).state==bem::RunState::NoNewOrders,"crossed book halts");
}
void test_snapshot_bridge(){
    const auto g=bem::parse_exchange_grid(exchange,"NVDAUSDT");
    const auto rules=bem::parse_instrument_rules(exchange,"NVDAUSDT");
    {   // Snapshot newer than everything buffered: keep it and bridge on a later event.
        bem::MarketEngine e(rules,kNoWarmup);
        check(e.on_depth(bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000)),"buffer before snapshot");
        auto newer=bem::parse_depth_snapshot(snapshot,g);newer.last_update_id=105;
        check(e.on_snapshot(newer)==bem::BridgeStatus::AwaitingEvents,"snapshot waits for bridge event");
        check(e.book().pending_snapshot() && !e.book().awaiting_snapshot(),"snapshot kept pending");
        check(e.health(1'000'000'000).reason=="AWAITING_BRIDGE_EVENT","pending reason");
        check(e.on_depth(delta(102,104,101,1'050'000'000,{},{})),"event older than snapshot dropped");
        check(e.book().stale_events_dropped()==2,"stale events counted");
        check(e.on_depth(delta(105,106,104,1'100'000'000,{{18000,700}},{})),"bridge event");
        check(e.book().state()==bem::DataState::Synced && e.book().last_update_id()==106,"bridged later");
        check(e.on_depth(delta(107,107,106,1'150'000'000,{},{{18003,100}})),"pu chain after late bridge");
    }
    {   // Snapshot older than the buffered stream: drop it, keep events, bridge the next one.
        bem::MarketEngine e(rules,kNoWarmup);
        check(e.on_depth(delta(200,205,199,1'000'000'000,{{18000,100}},{}))&&
              e.on_depth(delta(206,210,205,1'100'000'000,{},{{18002,100}})),"buffer newer stream");
        check(e.on_snapshot(bem::parse_depth_snapshot(snapshot,g))==bem::BridgeStatus::SnapshotTooOld,"old snapshot");
        check(e.book().awaiting_snapshot() && e.book().stale_snapshots()==1,"refetch requested");
        auto fresh=bem::parse_depth_snapshot(snapshot,g);fresh.last_update_id=203;
        check(e.on_snapshot(fresh)==bem::BridgeStatus::Synced && e.book().last_update_id()==210,"fresh snapshot bridges");
    }
    {   // A pending snapshot overtaken by the stream is dropped when the first newer event arrives.
        bem::MarketEngine e(rules,kNoWarmup);
        check(e.on_depth(bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000)),"buffer");
        auto newer=bem::parse_depth_snapshot(snapshot,g);newer.last_update_id=105;
        check(e.on_snapshot(newer)==bem::BridgeStatus::AwaitingEvents,"pending");
        check(e.on_depth(delta(110,112,109,1'100'000'000,{},{})),"event beyond snapshot buffered");
        check(e.book().awaiting_snapshot() && e.book().stale_snapshots()==1,"pending snapshot discarded");
    }
    {   // Every buffered event after the bridge must honour pu.
        bem::MarketEngine e(rules,kNoWarmup);
        auto first=bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000);first.last=100;
        auto second=bem::parse_depth_delta(delta2,"NVDAUSDT",g,1'100'000'000);
        second.first=100;second.last=101;second.previous=999;
        check(e.on_depth(first)&&e.on_depth(second),"buffer bridge with duplicate boundary");
        check(e.on_snapshot(bem::parse_depth_snapshot(snapshot,g))==bem::BridgeStatus::Failed,"second event must honor pu");
        check(e.book().state()==bem::DataState::Invalid,"pu mismatch invalidates bridged book");
    }
    {
        bem::OrderBook book(4,2,2);
        check(book.buffer_or_apply(delta(1,1,0,1,{},{}))&&book.buffer_or_apply(delta(2,2,1,2,{},{})),"buffer fills");
        check(!book.buffer_or_apply(delta(3,3,2,3,{},{})) && book.error()=="depth bootstrap buffer overflow","buffer bounded");
    }
}
void test_known_range(){
    bem::OrderBook book(4,8,2);
    check(book.buffer_or_apply(delta(99,101,98,1,{{17985,1},{17980,1}},{})),"buffer deep levels");
    check(book.seed(book_snapshot(100,{{18000,5},{17990,2}},{{18002,4},{18010,3}}))==bem::BridgeStatus::Synced,"seed");
    check(book.bids().size()==4 && book.known_levels(true)==2 && book.known_levels(false)==2,"known prefix");
    check(book.buffer_or_apply(delta(102,102,101,2,{{17988,1}},{})),"better unknown level replaces worst");
    check(book.buffer_or_apply(delta(103,103,102,3,{{17995,1}},{})),"known level replaces unknown");
    check(book.buffer_or_apply(delta(104,104,103,4,{{17970,1}},{})),"worst unknown level dropped");
    check(book.buffer_or_apply(delta(105,105,104,5,{{17992,1}},{})),"known level fills capacity");
    check(book.pruned_levels()==4 && book.bids().back().price_ticks==17990,"pruning stays outside known range");
    check(!book.buffer_or_apply(delta(106,106,105,6,{{17991,1}},{})) &&
          book.error()=="invalid or over-capacity level","known levels never pruned");

    bem::OrderBook moving(8,8,2);
    check(moving.buffer_or_apply(delta(99,101,98,1,{{17980,1}},{})),"buffer");
    check(moving.seed(book_snapshot(100,{{18000,5},{17990,2}},{{18002,4},{18010,3}}))==bem::BridgeStatus::Synced,"seed");
    check(!moving.buffer_or_apply(delta(102,102,101,2,{{18000,0},{17990,0}},{})) &&
          moving.error()=="book moved beyond snapshot depth","best bid outside snapshot range");
}
void test_engine_health(){
    const auto rules=bem::parse_instrument_rules(exchange,"NVDAUSDT");
    const auto g=rules.grid;
    {
        bem::MarketEngine e(rules);
        check(e.on_depth(bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000)),"buffer");
        check(e.on_snapshot(bem::parse_depth_snapshot(snapshot,g))==bem::BridgeStatus::Synced,"bridge");
        e.on_mark_price(bem::parse_mark_price(mark180,"NVDAUSDT",1'000'000'000));
        check(e.health(1'100'000'000).reason=="STABILIZING","default warmup window");
        check(e.on_depth(bem::parse_depth_delta(delta2,"NVDAUSDT",g,1'100'000'000)),"depth");
        check(e.on_depth(delta(103,103,102,1'450'000'000,{},{{18003,200}})),"depth");
        e.on_mark_price(bem::parse_mark_price(mark180,"NVDAUSDT",1'450'000'000));
        check(e.health(1'550'000'000).state==bem::RunState::Ready,"ready after warmup");
    }
    {
        bem::MarketEngine e(rules,kNoWarmup);
        check(e.on_depth(bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000)),"buffer");
        check(e.on_snapshot(bem::parse_depth_snapshot(snapshot,g))==bem::BridgeStatus::Synced,"bridge");
        check(e.health(1'050'000'000).reason=="AWAITING_MARKET_STREAM","market stream required");
        check(e.on_trade(agg(1,18001,10,10,false,1'050'000'000)),"trade");
        check(e.health(1'060'000'000).reason=="AWAITING_MARK_PRICE","mark required for PERCENT_PRICE");
        e.on_mark_price(bem::parse_mark_price(mark180,"NVDAUSDT",1'060'000'000));
        check(e.health(1'070'000'000).state==bem::RunState::Ready,"ready");
        check(e.on_depth(delta(102,102,101,4'200'000'000,{},{{18002,100}})),"fresh depth");
        check(e.health(4'250'000'000).reason=="STALE_MARKET_STREAM","silent market stream halts");
    }
    {
        bem::MarketEngine e(rules);
        check(e.on_depth(bem::parse_depth_delta(delta1,"NVDAUSDT",g,1'000'000'000)),"late snapshot buffer");
        check(e.on_snapshot(bem::parse_depth_snapshot(snapshot,g),1'700'000'000)==bem::BridgeStatus::Synced,
              "late snapshot bridge");
        e.on_mark_price(bem::parse_mark_price(mark180,"NVDAUSDT",1'700'000'000));
        check(e.on_depth(bem::parse_depth_delta(delta2,"NVDAUSDT",g,1'800'000'000)),"late snapshot depth");
        check(e.health(1'900'000'000).reason=="STABILIZING","warmup begins after snapshot arrival");
        check(e.on_depth(delta(103,103,102,2'100'000'000,{},{{18003,200}})),"warmup depth");
        check(e.health(2'210'000'000).state==bem::RunState::Ready,"warmup expires after snapshot arrival");
    }
    {
        auto e=ready_market();
        check(e->on_depth(delta(103,103,102,4'200'000'000,{},{{18003,200}})),"fresh depth after mark silence");
        check(e->on_trade(agg(30,18001,10,10,false,4'200'000'000)),"fresh trade after mark silence");
        check(e->health(4'250'000'000).reason=="STALE_MARK_PRICE",
              "active trades cannot mask stale mark price");
    }
}
void test_features(){
    auto m=ready_market();
    check(m->on_trade(agg(30,18001,100,100,false,1'000'000'000)),"buy aggressor");
    check(m->on_trade(agg(31,18001,50,50,true,1'350'000'000)),"sell aggressor");
    const auto h=m->health(1'390'000'000);
    check(h.state==bem::RunState::Ready,"features ready");
    const auto& f=h.features;
    check(f.trade_imbalance[0]==-1.0 && f.trade_imbalance[1]==-1.0,"short windows see the sell");
    check(std::abs(f.trade_imbalance[2]-1.0/3.0)<1e-12 && std::abs(f.trade_imbalance_1s-1.0/3.0)<1e-12,"long windows");
    check(std::abs(f.spread_bps-2.0/18001.0*1e4)<1e-9 && f.microprice_offset_bps>0,"bps units");
    check(f.ofi_steps[0]==0 && f.ofi_steps[2]==100 && f.ofi_steps[3]==100,"L1 order-flow imbalance");
    check(f.obi_valid[0] && !f.obi_valid[1] && std::abs(f.obi[0]-1.0/3.0)<1e-12,"missing levels invalidate OBI");
    check(f.last_trade_id==31 && f.last_trade_ns==1'350'000'000,"last trade carried");
}
void test_bbo_check(){
    auto m=ready_market();
    const auto g=m->grid();
    auto ticker=[&](const char* json){return bem::parse_book_ticker(json,"NVDAUSDT",g,1'200'000'000);};
    m->on_ticker(ticker(R"({"e":"bookTicker","u":102,"E":1,"s":"NVDAUSDT","b":"180.00","B":"6.00","a":"180.02","A":"3.00"})"));
    m->on_ticker(ticker(R"({"e":"bookTicker","u":102,"E":1,"s":"NVDAUSDT","b":"180.00","B":"6.00","a":"180.02","A":"3.00"})"));
    check(m->bbo_checks()==1 && m->bbo_mismatches()==0,"matching BBO counted once");
    check(m->on_depth(delta(103,103,102,1'200'000'000,{},{{18002,200}})),"depth");
    m->on_ticker(ticker(R"({"e":"bookTicker","u":103,"E":1,"s":"NVDAUSDT","b":"180.00","B":"6.00","a":"180.02","A":"5.00"})"));
    check(m->bbo_checks()==2 && m->bbo_mismatches()==1,"mismatch at same update ID");
    check(m->health(1'250'000'000).reason=="BBO_MISMATCH","BBO mismatch blocks new orders");
    m->on_ticker(ticker(R"({"e":"bookTicker","u":104,"E":1,"s":"NVDAUSDT","b":"180.00","B":"6.00","a":"180.02","A":"2.00"})"));
    check(m->bbo_checks()==2,"ticker ahead of book waits");
    check(m->on_depth(delta(104,104,103,1'300'000'000,{},{{18003,100}})),"depth catches up");
    check(m->bbo_checks()==3 && m->bbo_mismatches()==1,"compared when depth reaches ticker ID");
    check(m->health(1'350'000'000).reason=="BBO_MISMATCH","later matching ticker cannot clear fault");
}
void test_parser(){
    const auto g=bem::parse_exchange_grid(exchange,"NVDAUSDT");
    const auto wrapped=std::string("{\"stream\":\"nvdausdt@depth@100ms\",\"data\":")+delta1+"}";
    check(bem::parse_depth_delta(wrapped,"NVDAUSDT",g,1).last==101,"combined wrapper");
    fails([&]{(void)bem::parse_depth_delta(delta1,"TSLAUSDT",g,1);});
    fails([&]{(void)bem::parse_depth_delta(R"({"s":"NVDAUSDT","U":1})","NVDAUSDT",g,1);});
    const auto b=bem::parse_book_ticker(R"({"e":"bookTicker","u":77,"E":1200,"s":"NVDAUSDT","b":"180.00","B":"1.00","a":"180.02","A":"2.00"})","NVDAUSDT",g,1);
    check(b.bid_ticks==18000&&b.ask_ticks==18002&&b.update_id==77,"book ticker parse");
    const auto t=bem::parse_agg_trade(R"({"e":"aggTrade","E":1,"s":"NVDAUSDT","a":9,"p":"180.00","q":"1.00","nq":"0.40","T":1,"m":true})","NVDAUSDT",g,1);
    check(t.qty_steps==100 && t.normal_qty_steps==40,"aggTrade nq");
    check(bem::parse_agg_trade(trade,"NVDAUSDT",g,1).normal_qty_steps==50,"nq defaults to q");
    fails([&]{(void)bem::parse_agg_trade(R"({"e":"aggTrade","E":1,"s":"NVDAUSDT","a":9,"p":"180.00","q":"1.00","nq":"2.00","T":1,"m":true})","NVDAUSDT",g,1);});
    const auto mark=bem::parse_mark_price(R"({"e":"markPriceUpdate","E":1200,"s":"NVDAUSDT","p":"180.01234567","i":"180.01","r":"-0.00000100","T":2000})","NVDAUSDT",1);
    check(mark.mark_atoms==18'001'234'567LL && mark.funding_rate_atoms==-100,"mark precision and funding");
    fails([&]{(void)bem::parse_mark_price(R"({"s":"TSLAUSDT","p":"180","i":"180","r":"0","E":1,"T":2})","NVDAUSDT",1);});
}
void test_clock(){
    // Server 1000.105 s, local request 1000.000 s and response 1000.010 s: offset +100 ms, +/-5 ms.
    const bem::ClockSample sample{1'000'105,1'000'000'000'000,1'000'010'000'000};
    const auto clock=bem::estimate_clock(sample);
    check(clock.offset_ns==100'000'000 && clock.uncertainty_ns==5'000'000 && clock.samples==1,"clock estimate");
    const auto back=bem::parse_clock_sync(bem::clock_sync_payload(sample));
    check(back.server_ms==sample.server_ms && back.request_utc_ns==sample.request_utc_ns &&
          back.response_utc_ns==sample.response_utc_ns,"clock sync payload roundtrip");
    fails([]{(void)bem::estimate_clock({1,20,10});});
    fails([]{(void)bem::parse_clock_sync(R"({"server_ms":1})");});
    bem::StreamStats stats;
    stats.arrived(1'000'000'000);stats.arrived(1'500'000'000);
    check(stats.count==2 && stats.max_gap_ns==500'000'000,"arrival gap");
    stats.aged_by(2'000'000'000,1'995,{});
    check(stats.aged==0,"no age without a clock estimate");
    stats.aged_by(2'000'000'000,2'095,clock);   // 2.000 s + 100 ms offset - 2.095 s = 5 ms
    stats.aged_by(2'000'000'000,2'200,clock);   // event after the corrected receive time
    check(stats.aged==2 && stats.negative_age==1 && stats.age.max_ns()==5'000'000,"clock-corrected age");
    check(bem::stream_index(bem::RecordKind::DepthDelta)==0 && bem::stream_index(bem::RecordKind::MarkPrice)==3 &&
          bem::stream_index(bem::RecordKind::ClockSync)==4,"stream index");
}
void test_record(){
    const auto control=bem::reconnect_control_payload(1,"scheduled");
    check(bem::parse_reconnect_control(control)==1,"reconnect control roundtrip");
    check(bem::parse_reconnect_control(bem::reconnect_control_payload(2,"depth_invalid"))==2,
          "depth resync control roundtrip");
    fails([&]{(void)bem::reconnect_control_payload(0,"scheduled");});
    fails([&]{(void)bem::parse_reconnect_control(R"({"event":"reconnect","generation":0,"reason":"scheduled"})");});
    fails([&]{(void)bem::parse_reconnect_control(R"({"event":"other","generation":1,"reason":"scheduled"})");});
    check(bem::parse_reconnect_control(bem::reconnect_control_payload(3,"bootstrap_timeout"))==3,
          "bootstrap timeout control roundtrip");
    fails([&]{(void)bem::reconnect_control_payload(1,"unknown");});
    const auto path=(std::filesystem::temp_directory_path()/"bem_core_test.bem").string();
    std::filesystem::remove(path);
    {
        bem::RecordWriter w(path);w.append(bem::RecordKind::ExchangeInfo,exchange,1,2);
        fails_with([&]{w.append(bem::RecordKind::DepthDelta,delta1,3,4);},
                   "invalid record ingress sequence");
        w.append(bem::RecordKind::DepthDelta,delta1,3,4,77);w.flush();
    }
    fails([&]{bem::RecordWriter duplicate(path);});
    {bem::RecordReader r(path);bem::RawRecord v;
        check(r.next(v)&&v.payload==exchange&&v.seq==0,"record first");
        check(r.next(v)&&v.payload==delta1&&v.seq==77&&v.receive_mono_ns==3,"record second");
        check(!r.next(v)&&!r.truncated_tail()&&r.format_version()==3,"record eof");}
    {std::fstream f(path,std::ios::binary|std::ios::in|std::ios::out);f.seekp(32);f.put('X');}
    fails_with([&]{bem::RecordReader r(path);bem::RawRecord v;(void)r.next(v);},"corrupt recording record");
    std::filesystem::remove(path);
    {
        bem::RecordWriter w(path);w.append(bem::RecordKind::ExchangeInfo,exchange,1,2);
        w.append(bem::RecordKind::DepthDelta,delta1,3,4,1);w.flush();
    }
    std::filesystem::resize_file(path,std::filesystem::file_size(path)-10);
    {bem::RecordReader r(path);bem::RawRecord v;
        check(r.next(v)&&!r.next(v)&&r.truncated_tail(),"truncated tail ends replay cleanly");}
    std::filesystem::remove(path);
    {   // BEM2: 32-byte header, CRC over the payload only.
        std::ofstream f(path,std::ios::binary);
        const std::string payload="123456789";
        const std::uint32_t magic=0x324D4542,size=9,crc=0xCBF43926;
        const std::uint8_t header_tail[4]={7,0,0,0};
        const std::int64_t mono=5,utc=6;
        f.write(reinterpret_cast<const char*>(&magic),4);f.write(reinterpret_cast<const char*>(&size),4);
        f.write(reinterpret_cast<const char*>(&crc),4);f.write(reinterpret_cast<const char*>(header_tail),4);
        f.write(reinterpret_cast<const char*>(&mono),8);f.write(reinterpret_cast<const char*>(&utc),8);
        f.write(payload.data(),9);
    }
    {bem::RecordReader r(path);bem::RawRecord v;
        check(r.next(v)&&v.kind==bem::RecordKind::Control&&v.payload=="123456789"&&r.format_version()==2,"BEM2 readable");}
    std::filesystem::remove(path);
}
void test_async_record(){
    const auto path=(std::filesystem::temp_directory_path()/"bem_async_test.bem").string();
    std::filesystem::remove(path);
    {
        bem::AsyncRecorder recorder(path);
        recorder.append(bem::RecordKind::ExchangeInfo,std::string(exchange),1,2);
        recorder.append(bem::RecordKind::DepthDelta,std::string(delta1),3,4,9);
        recorder.close();
        fails_with([&]{recorder.append(bem::RecordKind::DepthDelta,std::string(delta1),5,6);},"recorder is closed");
    }
    {
        bem::RecordReader reader(path);bem::RawRecord first,second;
        check(reader.next(first)&&reader.next(second)&&!reader.next(first),"async record count");
        check(first.kind==bem::RecordKind::ExchangeInfo && second.kind==bem::RecordKind::DepthDelta && second.seq==9,
              "async record order");
    }
    std::filesystem::remove(path);
}
void test_spsc(){
    bem::SpscRing<int,3> q;int v=0;
    check(q.try_push(1)&&q.try_push(2),"SPSC push");
    check(!q.try_push(3),"SPSC bounded");
    check(q.try_pop(v)&&v==1,"SPSC FIFO 1");
    check(q.try_pop(v)&&v==2,"SPSC FIFO 2");
    check(!q.try_pop(v),"SPSC empty");
}
void test_latency(){
    bem::LatencyHistogram h;
    h.observe(100);h.observe(1'500);h.observe(1'200'000);h.observe(20'000'000);
    check(h.count()==4 && h.quantile_upper_us(500)==2,"latency median bucket");
    check(h.quantile_upper_us(1000)==21'000,"millisecond bucket for network round trips");
    h.observe(2'000'000'000);
    check(h.quantile_upper_us(1000)==2'000'001,"overflow bucket reports the maximum");
}
void test_live_risk(){
    constexpr auto config=R"({"status":"specification_only_no_live_adapter","venue":"binance_usdm_live",
        "symbol_allowlist":["NVDAUSDT"],"margin_mode_required":"ISOLATED",
        "position_mode_required":"ONE_WAY","settlement_asset":"USDT",
        "target_order_notional_usdt":[50,100],
        "max_order_notional_usdt":100,"max_symbol_notional_usdt":500,
        "max_account_notional_usdt":1000,"target_leverage":5,"max_leverage":5,
        "daily_warning_loss_usdt":20,"daily_stop_new_loss_usdt":30,
        "daily_hard_loss_usdt":50,"cumulative_hard_loss_usdt":200,
        "maker_only_open":true,"maker_only_close":true,"taker_exit_reasons":[],
        "actual_fee_source":"GET /fapi/v1/commissionRate",
        "requires_private_order_and_account_reconciliation":true,
        "requires_positive_out_of_sample_net_edge":false})";
    auto limits=bem::parse_live_risk_limits(config);
    check(!limits.enabled && limits.max_order_atoms==100*bem::kAtomScale,"production config cannot place orders");
    bem::LiveAccountView a;
    a.reconciled=a.fresh=a.private_stream_healthy=a.isolated=a.one_way=a.usdt_settled=true;
    a.actual_fees_known=a.market_ready=a.loss_baseline_known=true;
    a.unknown_orders=false;a.leverage=5;
    a.symbol_worst_notional_atoms=400*bem::kAtomScale;
    a.account_worst_notional_atoms=900*bem::kAtomScale;
    a.affordable_additional_notional_atoms=100*bem::kAtomScale;
    bem::LiveOrderProposal o{"NVDAUSDT",true,false,false,bem::LiveExitReason::None,
                             200*bem::kAtomScale,bem::kAtomScale/2};
    check(!bem::check_live_order(limits,a,o).allow,"specification status closes gate");
    limits.enabled=true; // exercise the future adapter's final decision function
    check(bem::check_live_order(limits,a,o).allow,"exact notional limits allowed");
    o.qty_atoms+=1;
    check(!bem::check_live_order(limits,a,o).allow,"one atom over order cap blocked");
    o.qty_atoms-=1;
    a.affordable_additional_notional_atoms=99*bem::kAtomScale;
    check(!bem::check_live_order(limits,a,o).allow,"margin capacity blocks entry");
    a.affordable_additional_notional_atoms=100*bem::kAtomScale;
    a.daily_loss_atoms=20*bem::kAtomScale;
    check(bem::check_live_order(limits,a,o).warning,"daily warning emitted");
    a.daily_loss_atoms=30*bem::kAtomScale;
    check(bem::check_live_order(limits,a,o).stop_new &&
          !bem::check_live_order(limits,a,o).allow,"daily stop blocks entry");
    a.position_qty_atoms=bem::kAtomScale;
    o.buy=false;o.reduce_only=true;o.taker=true;o.exit_reason=bem::LiveExitReason::HardStop;
    check(!bem::check_live_order(limits,a,o).allow,"taker close blocked by maker-only policy");
    o.taker=false;
    check(bem::check_live_order(limits,a,o).allow,"maker reduce-only exit remains allowed");
    a.daily_loss_atoms=50*bem::kAtomScale;
    check(bem::check_live_order(limits,a,o).cancel_all,"daily hard stop requests cancel all");
    a.cumulative_loss_atoms=200*bem::kAtomScale;
    check(bem::check_live_order(limits,a,o).cancel_all,"cumulative hard stop requests cancel all");
    o.reduce_only=false;
    check(!bem::check_live_order(limits,a,o).allow,"taker entry prohibited");
    o.reduce_only=true;o.qty_atoms=a.position_qty_atoms+1;
    check(!bem::check_live_order(limits,a,o).allow,"reduce-only cannot reverse known position");
    o.qty_atoms=bem::kAtomScale/2;
    a.unknown_orders=true;
    check(!bem::check_live_order(limits,a,o).allow,"unknown orders close even exit gate");
    a.unknown_orders=false;a.leverage=6;
    check(!bem::check_live_order(limits,a,o).allow,"leverage above maximum blocked");
    a.leverage=5;o.symbol="BTCUSDT";
    check(!bem::check_live_order(limits,a,o).allow,"non-allowlisted symbol blocked");
}
void test_flow_overflow(){
    auto market=ready_market();
    bem::FeatureEngine features;
    bem::AggTrade sample_trade;
    sample_trade.qty_steps=1;sample_trade.receive_mono_ns=1'200'000'000;
    for(std::uint64_t id=1;id<=4'200;++id){sample_trade.id=id;features.on_trade(sample_trade);}
    check(features.flow_overflows()>0,"bounded flow ring reports overwritten live samples");
    check(features.compute(market->top(),market->book(),1'200'000'000).flow_truncated,
          "flow features flag incomplete one-second windows");
    check(!features.compute(market->top(),market->book(),2'300'000'000).flow_truncated,
          "truncated window clears after its maximum horizon");
}
void test_paper(){
    const bem::PaperLimits limits{100,100,10'000'000,20'000'000,32};
    {
        auto market=ready_market();
        const auto g=market->grid();
        bem::PaperBroker broker(limits);
        fails([&]{(void)broker.submit(bem::PaperSide::Buy,18002,100,*market,1'100'000'000);});
        const auto id=broker.submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000);
        fails([&]{(void)broker.submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000);});
        fails([&]{(void)broker.submit(bem::PaperSide::Sell,18001,100,*market,1'100'000'000);});
        auto t=bem::parse_agg_trade(trade,"NVDAUSDT",g,1'104'000'000);
        t.buyer_is_maker=true;
        broker.on_trade(t,*market);
        check(broker.orders().front().filled_steps==0,"no fill before exchange arrival");
        t.receive_mono_ns=1'110'000'000;t.id=24;
        broker.on_trade(t,*market);
        check(broker.orders().front().filled_steps==50,"paper partial fill");
        t.receive_mono_ns=1'104'000'000;
        broker.on_trade(t,*market);
        check(broker.orders().front().filled_steps==50,"duplicate trade cannot fill twice");
        t.id=25;
        broker.on_trade(t,*market);
        check(broker.orders().front().filled_steps==50,"trade before arrival cannot fill after ACK");
        check(broker.cancel(id,1'115'000'000),"cancel requested");
        t.receive_mono_ns=1'120'000'000;t.id=26;
        broker.on_trade(t,*market);
        check(broker.orders().front().state==bem::PaperState::Filled,"fill during cancel race");
        check(broker.position_steps()==100,"paper position");
        check(!broker.cancel(id,1'121'000'000),"filled order cannot cancel");
    }
    {
        auto market=ready_market();
        bem::PaperBroker reject(limits);
        check(reject.submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000)==1,"paper deterministic id");
        reject.advance(1'105'000'000,*market);
        check(market->on_depth(delta(103,103,102,1'105'000'000,{},{{18001,300}})),"move ask to paper quote");
        reject.on_book(*market,1'105'000'000);
        reject.advance(1'110'000'000,*market);
        check(reject.orders().front().state==bem::PaperState::Open,
              "cross after arrival does not retroactively reject GTX");
    }
    {   // An ACK due before the next book frame must use the preceding book.
        auto market=ready_market();
        bem::PaperBroker broker(limits);
        (void)broker.submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000);
        broker.advance(1'130'000'000,*market);
        check(market->on_depth(delta(103,103,102,1'130'000'000,{},{{18001,300}})),"quote reaches live order");
        broker.on_book(*market,1'130'000'000);
        check(broker.orders().front().state==bem::PaperState::Open,
              "later book cannot retroactively reject prior ACK");
    }
    {   // GTX is decided on exchange arrival, and an adverse print may precede ACK.
        auto market=ready_market();
        bem::PaperBroker broker(limits);
        (void)broker.submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000);
        broker.advance(1'105'000'000,*market);
        broker.on_trade(agg(80,18000,100,100,true,1'107'000'000),*market);
        check(broker.orders().front().state==bem::PaperState::Filled &&
              !broker.orders().front().acknowledged,"fill between arrival and ACK");
        bem::PaperBroker rejected(limits);
        (void)rejected.submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000);
        check(market->on_depth(delta(103,103,102,1'105'000'000,{},{{18001,300}})),"cross at arrival");
        rejected.advance(1'105'000'000,*market);
        check(rejected.orders().front().state==bem::PaperState::Rejected &&
              rejected.orders().front().reject_reason=="GTX post-only would cross at arrival",
              "cross at arrival rejects even if the book later recovers");
    }
    {   // A delayed public print is matched by exchange time across local cancel completion.
        auto market=ready_market();
        bem::PaperBroker broker(limits);
        (void)broker.submit(bem::PaperSide::Buy,18000,100,*market,1'100'000'000);
        broker.advance(1'110'000'000,*market);
        check(broker.cancel(1,1'111'000'000),"cancel in flight");
        broker.advance(1'140'000'000,*market);
        check(broker.orders().front().state==bem::PaperState::Canceled,"local cancel completed");
        auto late=agg(81,17999,100,100,true,1'180'000'000);
        late.event_mono_ns=1'125'000'000;
        broker.on_trade(late,*market);
        check(broker.position_steps()==100 && broker.late_fills()==1 &&
              broker.orders().front().state==bem::PaperState::Filled,
              "late print before cancel effective fills despite local cancellation");
        auto after=agg(82,17999,100,100,true,1'190'000'000);
        after.event_mono_ns=1'150'000'000;
        broker.on_trade(after,*market);
        check(broker.position_steps()==100,"print after cancel effective has no additional fill");
    }
    {   // Emergency taker action can only reduce a known position with no live orders.
        auto market=ready_market();
        bem::PaperBroker broker(limits);
        (void)broker.submit(bem::PaperSide::Buy,18000,100,*market,1'100'000'000);
        broker.advance(1'110'000'000,*market);
        broker.on_trade(agg(83,17999,100,100,true,1'120'000'000),*market);
        check(broker.position_steps()==100 && broker.position_entry_ticks()==18000,
              "entry basis tracks the filled price");
        const auto id=broker.flatten(*market,1'130'000'000);
        check(id==2 && broker.position_steps()==0 && broker.fills().back().type==bem::FillType::Taker &&
              broker.orders().back().reduce_only && broker.orders().back().state==bem::PaperState::Filled,
              "emergency taker closes but never reverses inventory");
        fails([&]{(void)broker.flatten(*market,1'140'000'000);});
    }
    {   // A quiet book at ACK is a risk-policy matter, not an exchange reject.
        auto market=ready_market();
        bem::PaperBroker broker(limits);
        (void)broker.submit(bem::PaperSide::Buy,18000,100,*market,1'390'000'000);
        broker.advance(1'410'000'000,*market);
        check(market->health(1'410'000'000).state==bem::RunState::Ready,"a quiet book is not stale");
        check(broker.orders().front().state==bem::PaperState::Open,"quiet local data does not reject");
        check(broker.cancel_all(1'410'000'000)==1 && broker.cancel_all(1'410'000'000)==0,"policy cancels once");
    }
    {
        auto market=ready_market();
        bem::PaperBroker broker(limits);
        (void)broker.submit(bem::PaperSide::Buy,18000,100,*market,1'100'000'000);
        market->reconnect();
        broker.advance(1'120'000'000,*market);
        check(broker.orders().front().state==bem::PaperState::Open && broker.orders().front().ack_book_unknown,
              "unknown ACK outcome stays live");
    }
    {   // Trade printed beyond our price fills us under both bounds.
        auto market=ready_market();
        bem::PaperBroker conservative(limits),optimistic({100,100,10'000'000,20'000'000,32,bem::kOptimisticQueue});
        for(auto* b:{&conservative,&optimistic}){
            (void)b->submit(bem::PaperSide::Buy,18000,100,*market,1'100'000'000);
            b->advance(1'120'000'000,*market);
            b->on_trade(agg(40,17998,500,500,true,1'130'000'000),*market);
            check(b->orders().front().state==bem::PaperState::Filled && b->orders().front().trade_through,"trade-through fill");
        }
    }
    {   // Displayed cancellations may be behind us; only the optimistic model advances.
        auto market=ready_market();
        bem::PaperBroker conservative(limits),optimistic({100,100,10'000'000,20'000'000,32,bem::kOptimisticQueue});
        for(auto* b:{&conservative,&optimistic}){
            (void)b->submit(bem::PaperSide::Buy,18000,100,*market,1'100'000'000);
            b->advance(1'120'000'000,*market);
        }
        check(conservative.orders().front().queue_ahead_steps==1200 &&
              optimistic.orders().front().queue_ahead_steps==600,"initial queue estimates");
        check(market->on_depth(delta(103,103,102,1'130'000'000,{{18000,100},{17990,500}},{})),"level shrinks");
        conservative.on_book(*market,1'130'000'000);optimistic.on_book(*market,1'130'000'000);
        check(conservative.orders().front().queue_ahead_steps==1200 &&
              optimistic.orders().front().queue_ahead_steps==100,"only optimistic queue advances on shrink");
        check(market->on_depth(delta(104,104,103,1'140'000'000,{{18000,0}},{})),"level gone");
        conservative.on_book(*market,1'140'000'000);optimistic.on_book(*market,1'140'000'000);
        check(conservative.orders().front().queue_ahead_steps==1200 &&
              optimistic.orders().front().queue_ahead_steps==0,"cancellation alone does not prove queue progress");
        for(auto* b:{&conservative,&optimistic})
            b->on_trade(agg(41,18000,30,30,true,1'150'000'000),*market);
        check(conservative.orders().front().filled_steps==0 && optimistic.orders().front().filled_steps==30,
              "only optimistic fill after unproven cancellation progress");
    }
    {   // RPI volume: the conservative bound depletes the queue with nq, the optimistic with q.
        auto market=ready_market();
        bem::PaperBroker conservative(limits),optimistic({100,100,10'000'000,20'000'000,32,bem::kOptimisticQueue});
        for(auto* b:{&conservative,&optimistic}){
            (void)b->submit(bem::PaperSide::Buy,18000,100,*market,1'100'000'000);
            b->advance(1'120'000'000,*market);
            b->on_trade(agg(42,18000,700,600,true,1'130'000'000),*market);
        }
        check(conservative.orders().front().filled_steps==0 && conservative.orders().front().queue_ahead_steps==600,"nq bound");
        check(optimistic.orders().front().state==bem::PaperState::Filled,"q bound");
    }
    {   // Counterfactual crossing quotes are credited only in the optimistic model.
        auto market=ready_market();
        bem::PaperBroker conservative(limits),optimistic({100,100,10'000'000,20'000'000,32,bem::kOptimisticQueue});
        for(auto* b:{&conservative,&optimistic}){
            (void)b->submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000);
            b->advance(1'120'000'000,*market);
        }
        auto step=[&](bem::DepthDelta d){
            check(market->on_depth(d),"crossing depth");
            conservative.on_book(*market,d.receive_mono_ns);optimistic.on_book(*market,d.receive_mono_ns);
        };
        step(delta(103,103,102,1'130'000'000,{},{{18001,40}}));
        check(conservative.orders().front().filled_steps==0 && optimistic.orders().front().filled_steps==40 &&
              optimistic.orders().front().book_cross,"cross fill is optimistic");
        step(delta(104,104,103,1'140'000'000,{},{{18003,250}}));
        check(optimistic.orders().front().filled_steps==40,"resting quote not credited twice");
        step(delta(105,105,104,1'150'000'000,{},{{18001,70}}));
        check(optimistic.orders().front().filled_steps==70,"only new crossing quantity fills");
        check(conservative.orders().front().filled_steps==0,"conservative bound ignores counterfactual quote fills");
    }
    {   // A crossing after exchange arrival can fill despite preceding local ACK.
        auto market=ready_market();
        bem::PaperBroker broker({100,100,10'000'000,20'000'000,32,bem::kOptimisticQueue});
        (void)broker.submit(bem::PaperSide::Buy,18001,100,*market,1'100'000'000);
        broker.advance(1'120'000'000,*market);
        check(market->on_depth(delta(103,103,102,1'105'000'000,{},{{18001,50}})),"late pre-ACK book frame");
        broker.on_book(*market,1'105'000'000);
        check(broker.orders().front().filled_steps==50,"post-arrival crossing may fill before local ACK");
    }
    {   // Exchange rules at submit.
        auto market=ready_market();
        bem::PaperBroker broker(limits);
        auto far=bem::parse_mark_price(mark180,"NVDAUSDT",1'100'000'000);far.mark_atoms=200*bem::kAtomScale;
        market->on_mark_price(far);
        fails_with([&]{(void)broker.submit(bem::PaperSide::Sell,18003,100,*market,1'100'000'000);},
                   "price below PERCENT_PRICE multiplierDown");
        fails_with([&]{(void)broker.submit(bem::PaperSide::Buy,17000,2,*market,1'100'000'000);},
                   "notional below MIN_NOTIONAL");
        auto blocked=ready_market(kNoWarmup,exchange_unknown);
        fails_with([&]{(void)broker.submit(bem::PaperSide::Buy,18000,100,*blocked,1'100'000'000);},
                   "unknown exchange filter NEW_FILTER");
    }
}
}
int main(){
    try{test_decimal();test_live_risk();test_rules();test_book();test_snapshot_bridge();test_known_range();test_engine_health();
        test_features();test_bbo_check();test_parser();test_clock();test_record();test_async_record();test_spsc();test_latency();test_flow_overflow();test_paper();
        std::cout<<"PASS "<<assertions<<" assertions\n";return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<"\n";return 1;}
}
