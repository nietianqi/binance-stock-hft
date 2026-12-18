// Top of book, depth lag, exchange-time ordering, fill models, the touch quoter, US
// sessions, the recording player and the backtest.
#include "bem/backtest.hpp"
#include "bem/clock.hpp"
#include "bem/engine.hpp"
#include "bem/json.hpp"
#include "bem/market_hours.hpp"
#include "bem/paper.hpp"
#include "bem/player.hpp"
#include "bem/record.hpp"
#include "bem/strategy.hpp"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
int assertions=0;
void check(bool condition,const char* message){++assertions;if(!condition)throw std::runtime_error(message);}
template<class F> void fails(F&& f){bool thrown=false;try{f();}catch(const std::exception&){thrown=true;}check(thrown,"expected failure");}
bool near(double a,double b){return std::abs(a-b)<1e-9;}

constexpr auto kExchange=R"({"symbols":[{"symbol":"NVDAUSDT","status":"TRADING","contractType":"TRADIFI_PERPETUAL","orderTypes":["LIMIT","MARKET","STOP"],
"timeInForce":["GTC","IOC","FOK","GTX","GTD"],"filters":[
{"filterType":"PRICE_FILTER","minPrice":"0.01000","maxPrice":"20000","tickSize":"0.01000"},
{"minQty":"0.01","filterType":"LOT_SIZE","maxQty":"30000","stepSize":"0.01"},
{"stepSize":"0.01","minQty":"0.01","filterType":"MARKET_LOT_SIZE","maxQty":"3000"},
{"filterType":"MAX_NUM_ORDERS","limit":200},{"filterType":"MIN_NOTIONAL","notional":"5"},
{"multiplierDecimal":"4","multiplierDown":"0.9700","filterType":"PERCENT_PRICE","multiplierUp":"1.0300"},
{"positionControlSide":"NONE","filterType":"POSITION_RISK_CONTROL"}]}]})";
constexpr auto kSnapshot=R"({"lastUpdateId":100,"bids":[["180.00","5.00"],["179.99","2.00"]],"asks":[["180.02","4.00"],["180.03","3.00"]]})";
constexpr auto kDelta1=R"({"e":"depthUpdate","E":1000,"s":"NVDAUSDT","U":99,"u":101,"pu":98,"b":[["180.00","6.00"]],"a":[["180.02","4.00"]]})";
constexpr auto kDelta2=R"({"e":"depthUpdate","E":1100,"s":"NVDAUSDT","U":102,"u":102,"pu":101,"b":[["179.99","0"]],"a":[["180.02","3.00"]]})";
constexpr auto kMark=R"({"e":"markPriceUpdate","E":1100,"s":"NVDAUSDT","p":"180.00000000","i":"180.00","r":"0.00010000","T":2000})";
constexpr bem::EngineConfig kNoWarmup{.stabilize_ns=0};

bem::DepthDelta delta(std::uint64_t first,std::uint64_t last,std::uint64_t previous,std::int64_t ns,
                      std::vector<bem::Level> bids,std::vector<bem::Level> asks){
    bem::DepthDelta d;d.first=first;d.last=last;d.previous=previous;d.exchange_time_ms=1;d.receive_mono_ns=ns;
    d.bids=std::move(bids);d.asks=std::move(asks);return d;
}
bem::BookTicker ticker(std::uint64_t id,std::int64_t bid,std::int64_t bid_qty,std::int64_t ask,std::int64_t ask_qty,std::int64_t ns){
    bem::BookTicker t;t.update_id=id;t.bid_ticks=bid;t.bid_steps=bid_qty;t.ask_ticks=ask;t.ask_steps=ask_qty;
    t.exchange_time_ms=1;t.receive_mono_ns=ns;return t;
}
bem::AggTrade agg(std::uint64_t id,std::int64_t price,std::int64_t qty,bool buyer_is_maker,std::int64_t ns,std::int64_t event_ns){
    bem::AggTrade t;t.id=id;t.price_ticks=price;t.qty_steps=qty;t.normal_qty_steps=qty;t.exchange_time_ms=1;
    t.receive_mono_ns=ns;t.event_mono_ns=event_ns;t.buyer_is_maker=buyer_is_maker;return t;
}
// Synced at update 102: bid 180.00 x 6.00, asks 180.02 x 3.00 and 180.03 x 3.00; mark 180.00.
std::unique_ptr<bem::MarketEngine> ready_market(){
    auto m=std::make_unique<bem::MarketEngine>(bem::parse_instrument_rules(kExchange,"NVDAUSDT"),kNoWarmup);
    const auto& g=m->grid();
    check(m->on_depth(bem::parse_depth_delta(kDelta1,"NVDAUSDT",g,1'000'000'000)),"fixture buffer");
    check(m->on_snapshot(bem::parse_depth_snapshot(kSnapshot,g))==bem::BridgeStatus::Synced,"fixture bridge");
    check(m->on_depth(bem::parse_depth_delta(kDelta2,"NVDAUSDT",g,1'100'000'000)),"fixture depth");
    m->on_mark_price(bem::parse_mark_price(kMark,"NVDAUSDT",1'100'000'000));
    return m;
}
std::int64_t utc_ns(int y,unsigned mo,unsigned d,int h,int mi){
    using namespace std::chrono;
    const auto t=sys_days{year{y}/month{mo}/day{d}}+hours{h}+minutes{mi};
    return duration_cast<nanoseconds>(t.time_since_epoch()).count();
}

void test_top_of_book(){
    auto m=ready_market();
    check(m->top().source==bem::TopOfBook::Source::Depth && m->top().update_id==102 &&
          m->top().bid_ticks==18000 && m->top().ask_ticks==18002,"top from synced depth");
    // bookTicker reports update 105 with a new best bid before L2 has it.
    m->on_ticker(ticker(105,18001,100,18002,200,1'200'000'000));
    check(m->top().source==bem::TopOfBook::Source::Ticker && m->top().update_id==105 && m->top().bid_ticks==18001,
          "ticker ahead of L2 sets the top");
    check(m->book().bids().front().price_ticks==18000,"ticker never writes L2");
    check(bem::best_price(bem::PaperSide::Buy,*m)==18001,"best price follows the top");
    const auto h=m->health(1'250'000'000);
    check(h.state==bem::RunState::Ready && h.features.top_from_ticker && h.features.spread_ticks==1 &&
          h.features.top_update_id==105,"L1 features from the ticker");
    bem::PaperBroker broker({100,100,10'000'000,20'000'000,32});
    fails([&]{(void)broker.submit(bem::PaperSide::Sell,18001,100,*m,1'250'000'000);}); // crosses the ticker bid
    check(broker.submit(bem::PaperSide::Buy,18001,100,*m,1'250'000'000)==1,"join the ticker bid");
    m->on_ticker(ticker(104,18000,600,18002,300,1'260'000'000));
    check(m->top().update_id==105,"an older ticker never moves the top back");
    check(m->on_depth(delta(103,106,102,1'300'000'000,{{18001,100}},{{18002,200}})),"L2 passes the ticker");
    check(m->top().source==bem::TopOfBook::Source::Depth && m->top().update_id==106 && m->top().bid_ticks==18001,
          "newer depth takes the top back");
    m->reconnect();
    check(!m->top().valid(),"reconnect clears the top");
}
void test_depth_lag(){
    auto m=ready_market();
    m->on_ticker(ticker(105,18001,100,18002,200,1'200'000'000));
    check(m->health(2'150'000'000).state==bem::RunState::Ready,"L2 behind the ticker within budget");
    check(m->health(2'250'000'000).reason=="DEPTH_LAGGING","L2 behind the ticker beyond budget");
    m->on_ticker(ticker(107,18001,100,18002,200,2'260'000'000));
    check(m->health(2'270'000'000).reason=="DEPTH_LAGGING","a newer ticker does not restart the wait");
    check(m->on_depth(delta(103,105,102,2'280'000'000,{{18001,100}},{})),"L2 reaches the first lagged update");
    const auto h=m->health(2'300'000'000);
    check(h.state==bem::RunState::Ready && h.depth_lag_ns==40'000'000,"the next wait starts at the newest ticker");
    check(m->on_depth(delta(106,107,105,2'320'000'000,{},{{18002,200}})),"L2 reaches the newest ticker");
    check(m->health(2'330'000'000).depth_lag_ns==0 && m->bbo_mismatches()==0,"lag cleared and BBO agrees");
}
void test_event_time(){
    // Received 1.5 s local (10,000 s UTC); pushed at E, 10 ms before receipt with a zero
    // offset; executed at T = E - 150 ms.
    bem::ClockEstimate clock;clock.samples=1;
    bem::AggTrade t;t.receive_mono_ns=1'500'000'000;t.event_time_ms=9'999'990;t.exchange_time_ms=9'999'840;
    bem::align_event_time(t,10'000'000'000'000,clock);
    check(t.event_mono_ns==1'340'000'000,"trade time on the local clock");
    bem::align_event_time(t,10'000'000'000'000,{});
    check(t.event_mono_ns==1'350'000'000,"without a clock only the push delay is removed");
    // Order sent at 1.30 s: at the exchange 1.35 s, ACK 1.40 s.
    auto m=ready_market();
    bem::PaperBroker broker({100,100,100'000'000,20'000'000,32,bem::kOptimisticQueue});
    (void)broker.submit(bem::PaperSide::Buy,18000,100,*m,1'300'000'000);
    check(broker.active(bem::PaperSide::Buy)==&broker.orders().front() && !broker.active(bem::PaperSide::Sell),
          "active order per side");
    broker.on_trade(agg(50,18000,700,true,1'500'000'000,1'340'000'000),*m);
    const auto& o=broker.orders().front();
    check(o.acknowledged && o.filled_steps==0 && o.queue_ahead_steps==600,"trade before arrival cannot touch the queue");
    broker.on_trade(agg(51,18000,700,true,1'510'000'000,1'360'000'000),*m);
    check(o.filled_steps==100 && broker.fills().size()==1 && broker.fills()[0].event_ns==1'360'000'000 &&
          broker.fills()[0].ns==1'510'000'000 && broker.fills()[0].type==bem::FillType::Queue,"trade after arrival fills");
    check(!broker.active(bem::PaperSide::Buy) && !broker.cancel(1,1'520'000'000) && !broker.cancel(99,1'520'000'000),
          "a filled order leaves the active set");
}
void test_fill_models(){
    auto m=ready_market();
    bem::PaperBroker stress({100,100,10'000'000,20'000'000,32,bem::kStressQueue}),
                     conservative({100,100,10'000'000,20'000'000,32,bem::kConservativeQueue});
    for(auto* b:{&stress,&conservative}){
        (void)b->submit(bem::PaperSide::Buy,18000,100,*m,1'100'000'000);
        b->advance(1'120'000'000,*m);
    }
    check(stress.orders().front().queue_at_submit_steps==1200 && stress.orders().front().queue_at_ack_steps==1200,
          "stress queue is the conservative queue");
    check(m->on_depth(delta(103,103,102,1'130'000'000,{{18000,0},{17999,500}},{{18000,40}})),"ask reaches our bid");
    for(auto* b:{&stress,&conservative})b->on_book(*m,1'130'000'000,1'104'000'000);
    check(stress.fills().empty(),"a crossing before our arrival does not fill");
    check(m->on_depth(delta(104,104,103,1'140'000'000,{},{{18000,70}})),"more crossing size");
    for(auto* b:{&stress,&conservative})b->on_book(*m,1'140'000'000,1'135'000'000);
    check(stress.fills().size()==1 && stress.fills()[0].type==bem::FillType::Cross && stress.fills()[0].qty_steps==70 &&
          stress.fills()[0].event_ns==1'135'000'000,"stress credits crossing quotes");
    check(conservative.fills().empty() && conservative.orders().front().state==bem::PaperState::Open,
          "conservative ignores crossing quotes");
    check(bem::fill_type_name(bem::FillType::Through)=="through","fill type names");
}
void test_quoter(){
    auto m=ready_market();
    std::vector<bem::PaperOrder> orders;
    std::vector<bem::OrderIntent> out;
    const auto decide=[&](bem::TouchQuoter& q,std::int64_t now,std::int64_t position){
        out.clear();const auto h=m->health(now);
        std::array<const bem::PaperOrder*,2> active{};
        for(const auto& o:orders)if(bem::PaperBroker::exposed(o))active[o.side==bem::PaperSide::Buy?0:1]=&o;
        q.on_market({*m,h,now,position,active},out);
    };
    const auto has=[&](bem::OrderIntent::Action action,bem::PaperSide side,std::string_view reason){
        for(const auto& i:out)if(i.action==action && i.side==side && i.reason==reason)return true;
        return false;
    };
    using A=bem::OrderIntent::Action;using S=bem::PaperSide;
    bem::TouchQuoter q({});
    decide(q,1'200'000'000,0);
    check(out.size()==2 && has(A::Place,S::Buy,"join") && has(A::Place,S::Sell,"join") &&
          out[0].price_ticks==18000 && out[1].price_ticks==18002 && out[0].qty_steps==100,"joins both touches");
    decide(q,1'200'000'000,100);
    check(out.size()==1 && has(A::Place,S::Sell,"exit") && out.front().reduce_only,
          "inventory permits only a reduce-only exit");
    bem::PaperOrder buy;buy.id=7;buy.side=S::Buy;buy.state=bem::PaperState::Open;buy.price_ticks=17999;
    buy.quantity_steps=100;buy.submit_ns=1'100'000'000;
    orders={buy};
    decide(q,1'250'000'000,0);
    check(out.size()==1 && has(A::Place,S::Sell,"join"),"a young order behind the touch is kept");
    decide(q,1'300'000'000,0);
    check(has(A::Cancel,S::Buy,"behind_touch") && out.front().order_id==7,"behind the touch after the minimum age");
    orders[0].price_ticks=18001;
    decide(q,1'300'000'000,0);
    check(has(A::Cancel,S::Buy,"ahead_of_touch"),"the touch left our price");
    orders[0].price_ticks=18000;
    decide(q,1'300'000'000,0);
    check(out.size()==1 && has(A::Place,S::Sell,"join"),"an order at the touch is kept");
    bem::TouchQuoter short_lived({.order_ttl_ns=150'000'000});
    decide(short_lived,1'300'000'000,0);
    check(has(A::Cancel,S::Buy,"ttl"),"TTL backstop");
    orders[0].state=bem::PaperState::CancelPending;
    decide(short_lived,1'300'000'000,0);
    check(out.size()==1 && has(A::Place,S::Sell,"join"),"a pending cancel is left to the venue");
    orders[0].state=bem::PaperState::Open;
    decide(q,5'000'000'000,0);
    check(out.size()==1 && has(A::Cancel,S::Buy,"health"),"not READY: cancel and never place");
    // A paper sell left through the market: never buy into it, and requote it.
    bem::PaperOrder sell=buy;sell.id=8;sell.side=S::Sell;sell.price_ticks=18000;
    orders={sell};
    decide(q,1'300'000'000,0);
    check(out.size()==1 && has(A::Cancel,S::Sell,"ahead_of_touch"),"no self-cross");
    // Bid 6.00 against ask 3.00: the microprice sits above the mid.
    orders.clear();
    bem::TouchQuoter gated({.gate=bem::TouchQuoterConfig::Gate::Microprice});
    decide(gated,1'200'000'000,0);
    check(m->health(1'200'000'000).features.microprice_offset_bps>0 && out.size()==1 && has(A::Place,S::Buy,"join"),
          "microprice gate quotes the favoured side only");
    orders={sell};orders[0].price_ticks=18002;
    decide(gated,1'300'000'000,0);
    check(has(A::Cancel,S::Sell,"gate"),"gate cancels the other side");
    orders.clear();
    bem::TouchQuoter strict({.gate=bem::TouchQuoterConfig::Gate::Microprice,.gate_entry=1000});
    decide(strict,1'200'000'000,0);
    check(out.empty(),"entry threshold blocks both sides");
    // The ask reads the offset as adverse; an exit band keeps it through a small flicker.
    const auto offset=m->health(1'300'000'000).features.microprice_offset_bps;
    bem::TouchQuoter tolerant({.gate=bem::TouchQuoterConfig::Gate::Microprice,.gate_exit=offset+0.01});
    orders={sell};orders[0].price_ticks=18002;
    decide(tolerant,1'300'000'000,0);
    check(!has(A::Cancel,S::Sell,"gate"),"exit band keeps a resting quote");
    orders.clear();
    decide(tolerant,1'300'000'000,0);
    check(out.size()==1 && has(A::Place,S::Buy,"join"),"entry still required to place");
    bem::TouchQuoter tight({.gate=bem::TouchQuoterConfig::Gate::Microprice,.gate_exit=offset-0.01});
    orders={sell};orders[0].price_ticks=18002;
    decide(tight,1'300'000'000,0);
    check(has(A::Cancel,S::Sell,"gate"),"beyond the exit band cancels");
    orders.clear();
    bem::TouchQuoter ofi({.gate=bem::TouchQuoterConfig::Gate::Ofi,.ofi_window=3});
    decide(ofi,1'200'000'000,0);
    const auto flow=m->health(1'200'000'000).features.ofi_steps[3];
    check(has(A::Place,S::Buy,"join")==(flow>0) && has(A::Place,S::Sell,"join")==(flow<0),
          "OFI gate requires a strictly directional signal");
    bem::TouchQuoter limited({.max_new_orders_per_minute_per_side=1});
    orders.clear();decide(limited,1'200'000'000,0);
    check(out.size()==2,"first quote pair passes the rate limit");
    decide(limited,1'300'000'000,0);
    check(out.empty(),"second quote pair is throttled within a minute");
    bem::TouchQuoter live_managed({.max_new_orders_per_minute_per_side=1,
                                   .live_managed_opening_orders=true});
    decide(live_managed,1'200'000'000,0);
    check(out.size()==1 && out[0].side==S::Buy,
          "live mode requests one opening order at a time");
    decide(live_managed,1'300'000'000,0);
    check(out.size()==1 && out[0].side==S::Buy,
          "unsubmitted live intents do not exhaust the order rate limit");
    bem::TouchQuoter emergency({.max_hold_ns=100'000'000,.stop_ticks=100});
    out.clear();auto health=m->health(1'200'000'000);
    emergency.on_market({*m,health,1'200'000'000,100,{},18000},out);
    check(out.size()==1 && out[0].reason=="exit" && out[0].reduce_only,
          "inventory closes independent of entry signal");
    out.clear();health=m->health(1'310'000'000);
    emergency.on_market({*m,health,1'310'000'000,100,{},18000},out);
    check(out.size()==1 && out[0].action==A::Flatten && out[0].reason=="hold_timeout",
          "hold timeout requests a taker emergency exit");
    bem::TouchQuoter stop({.stop_ticks=2});
    out.clear();health=m->health(1'200'000'000);
    stop.on_market({*m,health,1'200'000'000,100,{},18002},out);
    check(out.size()==1 && out[0].action==A::Flatten && out[0].reason=="hard_stop",
          "adverse bid move triggers the hard stop");
    check(bem::net_profit_exit_ticks(22'547'000'000LL,1'000'000,0,0,2,true)==22552,
          "long profit exit rounds upward to the exchange tick");
    check(bem::net_profit_exit_ticks(22'547'000'000LL,1'000'000,0,0,2,false)==22542,
          "short profit exit rounds downward to the exchange tick");
    check(bem::net_profit_exit_ticks(22'547'000'000LL,1'000'000,0,40'000,2,true)==22561,
          "a 4 bps exit fee is included before rounding the profit target");
    check(bem::net_profit_exit_ticks(22'547'000'000LL,1'000'000,0,0,1,true)==22550,
          "one bps net long target rounds upward");
    check(bem::net_profit_exit_ticks(22'547'000'000LL,1'000'000,0,0,1,false)==22544,
          "one bps net short target rounds downward");
    check(bem::net_profit_exit_ticks(22'547'000'000LL,1'000'000,0,40'000,1,true)==22559,
          "one bps target includes a 4 bps taker exit fee");
    bem::TouchQuoter one_bps_profit({.min_net_exit_bps=1});
    out.clear();health=m->health(1'200'000'000);
    one_bps_profit.on_market({*m,health,1'200'000'000,100,{},18002,18'002'000'000LL,0},out);
    check(out.size()==1 && out[0].action==A::Place && out[0].side==S::Sell &&
          out[0].price_ticks==18004 && out[0].reduce_only,
          "live one bps maker exit is placed above entry");
    bem::TouchQuoter profit({.max_hold_ns=100'000'000,.stop_ticks=2,.min_net_exit_bps=2});
    out.clear();health=m->health(1'200'000'000);
    profit.on_market({*m,health,1'200'000'000,100,{},18002,18'002'000'000LL,0},out);
    check(out.size()==1 && out[0].action==A::Place && out[0].side==S::Sell &&
          out[0].price_ticks==18006 && out[0].reduce_only,
          "profit mode immediately quotes a profitable reduce-only exit");
    out.clear();health=m->health(1'310'000'000);
    profit.on_market({*m,health,1'310'000'000,100,{},18002,18'002'000'000LL,0},out);
    check(out.size()==1 && out[0].action==A::Place && out[0].price_ticks==18006,
          "profit mode never turns hold timeout or adverse bid into a market exit");
    out.clear();health=m->health(1'320'000'000);
    profit.on_market({*m,health,1'320'000'000,-100,{},18000,18'000'000'000LL,0},out);
    check(out.size()==1 && out[0].action==A::Place && out[0].side==S::Buy &&
          out[0].price_ticks==17996 && out[0].reduce_only,
          "short profit mode quotes below its net breakeven threshold");
    out.clear();health=m->health(5'000'000'000);
    profit.on_market({*m,health,5'000'000'000,100,{},18002,18'002'000'000LL,0},out);
    check(out.size()==1 && out[0].action==A::Place && out[0].reduce_only &&
          out[0].price_ticks>=18006,
          "profit exit remains eligible when the public market feed is stale");
    fails([]{bem::TouchQuoter bad({.qty_steps=0});});
    fails([]{bem::TouchQuoter bad({.qty_steps=200,.max_abs_position_steps=100});});
    fails([]{bem::TouchQuoter bad({.ofi_window=4});});
    fails([]{bem::TouchQuoter bad({.gate_entry=-1,.gate_exit=0.5});});
    check(bem::gate_name(bem::TouchQuoterConfig::Gate::Ofi)=="ofi","gate names");
}
void test_market_hours(){
    check(bem::us_equity_session(utc_ns(2026,9,25,13,30))=="regular","09:30 EDT opens");
    check(bem::us_equity_session(utc_ns(2026,9,25,13,29))=="pre","09:29 EDT pre-market");
    check(bem::us_equity_session(utc_ns(2026,9,25,20,0))=="post","16:00 EDT post-market");
    check(bem::us_equity_session(utc_ns(2026,9,24,3,0))=="overnight","23:00 EDT overnight");
    check(bem::us_equity_session(utc_ns(2026,9,26,0,0))=="weekend","Friday 20:00 EDT weekend");
    check(bem::us_equity_session(utc_ns(2026,9,27,23,59))=="weekend","Sunday 19:59 EDT weekend");
    check(bem::us_equity_session(utc_ns(2026,9,28,0,0))=="overnight","Sunday 20:00 EDT overnight");
    check(bem::us_equity_session(utc_ns(2026,1,15,14,30))=="regular" &&
          bem::us_equity_session(utc_ns(2026,1,15,14,29))=="pre","EST in winter");
    check(bem::us_equity_session(utc_ns(2026,3,6,14,30))=="regular" &&
          bem::us_equity_session(utc_ns(2026,3,9,13,30))=="regular","daylight saving starts 8 March 2026");
    check(bem::us_equity_session(utc_ns(2026,11,2,13,30))=="pre" &&
          bem::us_equity_session(utc_ns(2026,11,2,14,30))=="regular","daylight saving ends 1 November 2026");
    check(bem::us_equity_session(0)=="unknown","unknown time");
}

// Thursday 2026-09-24 10:00 EDT; local monotonic 1 s at that instant.
const std::int64_t kUtc0=utc_ns(2026,9,24,14,0);
std::int64_t utc_at(std::int64_t mono){return kUtc0+mono-1'000'000'000;}
std::string depth_json(std::uint64_t id,std::int64_t mono,const char* bids,const char* asks){
    return R"({"e":"depthUpdate","E":)"+std::to_string(utc_at(mono)/1'000'000)+R"(,"s":"NVDAUSDT","U":)"+std::to_string(id)+
           R"(,"u":)"+std::to_string(id)+R"(,"pu":)"+std::to_string(id-1)+R"(,"b":)"+bids+R"(,"a":)"+asks+"}";
}
// Quotes join 180.00/180.02 at 1.1 s. A sell prints through our bid at 1.3 s (executed
// 1.15 s), the bid drops at 1.4 s, and at 1.5 s bids reach 180.02 while asks move to 180.03.
std::string write_recording(bool invalid=false){
    const auto path=(std::filesystem::temp_directory_path()/
        (invalid?"bem_strategy_invalid_test.bem":"bem_strategy_test.bem")).string();
    std::filesystem::remove(path);
    bem::RecordWriter w(path);
    std::uint64_t seq=0;
    const auto add=[&](bem::RecordKind kind,const std::string& payload,std::int64_t mono,bool ingress){
        w.append(kind,payload,mono,utc_at(mono),ingress?++seq:0);
    };
    add(bem::RecordKind::RunInfo,R"({"format":"BEM3","version":"test","run_id":"synthetic","config":{"symbol":"NVDAUSDT",)"
        R"("engine":{"public_liveness_ms":3000,"depth_lag_ms":1000,"stabilize_ms":0,"market_stale_ms":3000,"mark_stale_ms":3000}},)"
        R"("config_hash":"fnv1a64:0000000000000001"})",900'000'000,false);
    add(bem::RecordKind::ExchangeInfo,kExchange,900'000'000,false);
    add(bem::RecordKind::DepthDelta,kDelta1,1'000'000'000,true);
    add(bem::RecordKind::DepthSnapshot,kSnapshot,1'010'000'000,false);
    add(bem::RecordKind::DepthDelta,kDelta2,1'100'000'000,true);
    add(bem::RecordKind::MarkPrice,kMark,1'100'000'000,true);
    add(bem::RecordKind::Heartbeat,bem::heartbeat_payload("public",1'000'000),1'200'000'000,true);
    const auto trade_ms=utc_at(1'300'000'000)/1'000'000;
    add(bem::RecordKind::AggTrade,R"({"e":"aggTrade","E":)"+std::to_string(trade_ms)+R"(,"s":"NVDAUSDT","a":30,"p":"179.99","q":"2.00","T":)"+
        std::to_string(trade_ms-150)+R"(,"m":true})",1'300'000'000,true);
    add(bem::RecordKind::DepthDelta,depth_json(103,1'400'000'000,R"([["180.00","0"],["179.99","2.00"]])","[]"),1'400'000'000,true);
    add(bem::RecordKind::DepthDelta,depth_json(104,1'500'000'000,R"([["180.02","1.00"]])",R"([["180.02","0"]])"),1'500'000'000,true);
    for(const std::int64_t mono:{1'600'000'000LL,2'000'000'000LL,2'500'000'000LL,3'000'000'000LL})
        add(bem::RecordKind::Heartbeat,bem::heartbeat_payload("public",1'000'000),mono,true);
    add(bem::RecordKind::Heartbeat,bem::heartbeat_payload("market",1'000'000),3'000'000'000,true);
    if(invalid){
        auto broken=depth_json(105,3'100'000'000,"[]","[]");
        const auto at=broken.find("\"pu\":104");
        check(at!=std::string::npos,"synthetic gap fixture");
        broken.replace(at,8,"\"pu\":999");
        add(bem::RecordKind::DepthDelta,broken,3'100'000'000,true);
        add(bem::RecordKind::Control,bem::reconnect_control_payload(1,"depth_invalid"),3'200'000'000,false);
        add(bem::RecordKind::DepthDelta,kDelta1,3'300'000'000,true);
        add(bem::RecordKind::DepthSnapshot,kSnapshot,3'310'000'000,false);
        add(bem::RecordKind::MarkPrice,kMark,3'320'000'000,true);
    }
    w.flush();
    return path;
}
std::string slurp(const std::string& path){std::ifstream in(path);std::stringstream s;s<<in.rdbuf();return s.str();}
void test_player_and_backtest(){
    const auto path=write_recording();
    {
        bem::RecordingPlayer player(path,"NVDAUSDT");
        const auto s=player.run();
        check(s.recorded_config && s.config.stabilize_ns==0 && s.config_hash=="fnv1a64:0000000000000001" &&
              s.run_id=="synthetic","engine budgets come from RunInfo");
        check(s.heartbeats==6 && s.synced_generations==1 && s.trades==1 && s.format_version==3,"player summary");
        bem::RecordingPlayer adjusted(path,"NVDAUSDT",[](bem::EngineConfig& c){c.depth_lag_ns=2'000'000'000;});
        check(adjusted.run().config.depth_lag_ns==2'000'000'000,"override applied on top of RunInfo");
    }
    bem::BacktestConfig config;config.qty="1";config.fee_bps=1.0;
    const auto report=bem::run_backtest({path},"NVDAUSDT",config);
    check(report.exit_code()==0 && report.recordings.size()==1 && report.recordings[0].clean(),"clean backtest");
    const auto& conservative=report.models[0];
    const auto& stress=report.models[3];
    const auto through=static_cast<std::size_t>(bem::FillType::Through),cross=static_cast<std::size_t>(bem::FillType::Cross);
    // Buy 1.00 at 180.00 at 1.15 s: mid 180.01 until 1.4 s, 180.005 until 1.5 s, then 180.025.
    check(conservative.all.fills[through]==1 && conservative.all.total_fills()==1,"through fill in the conservative model");
    check(near(conservative.all.average_markout(through,0),1.0) && near(conservative.all.average_markout(through,1),2.5) &&
          near(conservative.all.average_markout(through,2),2.5) && std::isnan(conservative.all.average_markout(through,3)),
          "markouts on the exchange timeline; none past the recording");
    check(conservative.orders==4 && conservative.filled_orders==1 && conservative.canceled==2 &&
          conservative.cancel_requests.at("resize_exit")==1,
          "a resting opening quote is canceled when inventory requires reduce-only exit");
    check(near(conservative.pnl_ticks,250) && near(conservative.all.fee_ticks,180),"pnl at the last mid and fees");
    check(conservative.sessions.size()==1 && conservative.sessions.count("regular")==1,"fills tagged with the US session");
    // Stress also sells 1.00 at 180.02 when bids reach it at 1.5 s: mid 180.025 afterwards.
    check(stress.all.fills[through]==1 && stress.all.fills[cross]==1 && near(stress.all.average_markout(cross,0),-0.5) &&
          near(stress.all.average_markout(0),0.25),"stress counts the crossing fill");
    check(stress.orders==5 && stress.filled_orders==2 && near(stress.pnl_ticks,200),"stress manages inventory after a cross fill");
    check(stress.submit_refusals.empty() && conservative.submit_refusals.empty(),"no refused intents");
    check(report.study.samples>0 && report.study.stats[0][0].n>0,"signal study sampled");
    const auto bad_path=write_recording(true);
    const auto bad=bem::run_backtest({bad_path},"NVDAUSDT",config);
    check(bad.exit_code()==3 && !bad.recordings[0].clean() && bad.recordings[0].exposure_unknown &&
          bad.recordings[0].summary.reconnects==1 &&
          bad.models[0].all.total_fills()==0 && bad.study.samples==0,
          "invalid data excludes fills and signal study from comparable aggregates");
    check(!bad.fills.empty() && !bad.fills[0].comparable,
          "diagnostic rows remain visible but explicitly non-comparable");
    const auto temp=std::filesystem::temp_directory_path();
    const auto first=(temp/"bem_bt_a").string(),second=(temp/"bem_bt_b").string();
    bem::write_backtest_csv(report,first);
    bem::write_backtest_csv(bem::run_backtest({path},"NVDAUSDT",config),second);
    check(slurp(first+"_orders.csv")==slurp(second+"_orders.csv") && slurp(first+"_fills.csv")==slurp(second+"_fills.csv") &&
          slurp(first+"_fills.csv").find("conservative,0,regular,1,buy,through")!=std::string::npos,"deterministic CSV");
    for(const auto& p:{first+"_orders.csv",first+"_fills.csv",second+"_orders.csv",second+"_fills.csv",path,bad_path})
        std::filesystem::remove(p);
    fails([]{(void)bem::run_backtest({},"NVDAUSDT",{});});
}
}
int main(){
    try{test_top_of_book();test_depth_lag();test_event_time();test_fill_models();test_quoter();test_market_hours();
        test_player_and_backtest();
        std::cout<<"PASS "<<assertions<<" assertions\n";return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<"\n";return 1;}
}
