#include "bem/engine.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace bem {
std::string_view run_state_name(RunState s) noexcept {
    switch(s){
    case RunState::Bootstrap:return "BOOTSTRAP";
    case RunState::Warmup:return "WARMUP";
    case RunState::Ready:return "READY";
    case RunState::NoNewOrders:return "NO_NEW_ORDERS";
    }
    return "UNKNOWN";
}
MarketEngine::MarketEngine(InstrumentRules rules, EngineConfig config)
    : rules_(std::move(rules)),config_(config) {
    rules_.grid.validate();
    if(rules_.symbol.empty() || config_.depth_stale_ns<=0 || config_.stabilize_ns<0 ||
       config_.market_stale_ns<=0 || config_.mark_stale_ns<=0)
        throw std::invalid_argument("invalid market engine configuration");
}
void MarketEngine::reconnect() {
    book_.reset();features_.reset();ticker_={};mark_={};
    last_trade_id_=0;checked_ticker_id_=0;market_heartbeat_ns_=0;bridge_started_ns_=0;
    bbo_fault_=false;++generation_;
}
void MarketEngine::after_book_change(std::int64_t receive_ns) {
    if(book_.state()!=DataState::Synced)return;
    features_.on_book(book_,receive_ns);
    check_bbo();
}
bool MarketEngine::on_depth(const DepthDelta& d) {
    const auto was_synced=book_.state()==DataState::Synced;
    if(!book_.buffer_or_apply(d))return false;
    if(!was_synced && book_.state()==DataState::Synced)bridge_started_ns_=d.receive_mono_ns;
    after_book_change(d.receive_mono_ns);
    return true;
}
BridgeStatus MarketEngine::on_snapshot(const DepthSnapshot& s,std::int64_t receive_mono_ns) {
    const auto status=book_.seed(s);
    if(status==BridgeStatus::Synced){
        bridge_started_ns_=std::max(book_.last_receive_ns(),receive_mono_ns);
        after_book_change(book_.last_receive_ns());
    }
    return status;
}
bool MarketEngine::on_trade(const AggTrade& t) {
    if(t.id==0 || t.qty_steps<=0 || t.receive_mono_ns<=0 || t.id<=last_trade_id_)return false;
    last_trade_id_=t.id;features_.on_trade(t);
    market_heartbeat_ns_=std::max(market_heartbeat_ns_,t.receive_mono_ns);
    return true;
}
void MarketEngine::on_ticker(const BookTicker& t) { ticker_=t; check_bbo(); }
void MarketEngine::on_mark_price(const MarkPrice& m) {
    mark_=m; market_heartbeat_ns_=std::max(market_heartbeat_ns_,m.receive_mono_ns);
}
// bookTicker is observed, never written into L2. When both describe the same update ID
// they must agree; a mismatch means the local book is wrong.
void MarketEngine::check_bbo() {
    if(book_.state()!=DataState::Synced || ticker_.update_id==0 ||
       ticker_.update_id!=book_.last_update_id())return;
    if(checked_ticker_id_!=ticker_.update_id){
        checked_ticker_id_=ticker_.update_id;++bbo_checks_;
    }
    const auto& b=book_.bids().front(); const auto& a=book_.asks().front();
    if(b.price_ticks!=ticker_.bid_ticks || b.qty_steps!=ticker_.bid_steps ||
       a.price_ticks!=ticker_.ask_ticks || a.qty_steps!=ticker_.ask_steps){
        ++bbo_mismatches_;bbo_fault_=true;
    }
}
Health MarketEngine::health(std::int64_t now_ns) const {
    Health h; h.depth_update_id=book_.last_update_id(); h.generation=generation_;
    switch(book_.state()){
    case DataState::Invalid:h.state=RunState::NoNewOrders;h.reason=book_.error();return h;
    case DataState::Buffering:h.reason=book_.pending_snapshot()?"AWAITING_BRIDGE_EVENT":"AWAITING_SNAPSHOT";return h;
    case DataState::Synced:break;
    }
    if(bbo_fault_){h.state=RunState::NoNewOrders;h.reason="BBO_MISMATCH";return h;}
    h.book_age_ns=now_ns-book_.last_receive_ns();
    if(h.book_age_ns<0){h.state=RunState::NoNewOrders;h.reason="FUTURE_BOOK";return h;}
    if(h.book_age_ns>config_.depth_stale_ns){h.state=RunState::NoNewOrders;h.reason="STALE_BOOK";return h;}
    const auto bridge_age=now_ns-bridge_started_ns_;
    if(bridge_age<0){h.state=RunState::NoNewOrders;h.reason="FUTURE_BRIDGE";return h;}
    if(bridge_age<config_.stabilize_ns){h.state=RunState::Warmup;h.reason="STABILIZING";return h;}
    if(market_heartbeat_ns_==0){h.state=RunState::Warmup;h.reason="AWAITING_MARKET_STREAM";return h;}
    if(now_ns-market_heartbeat_ns_>config_.market_stale_ns){h.state=RunState::NoNewOrders;h.reason="STALE_MARKET_STREAM";return h;}
    // PERCENT_PRICE cannot be checked without a mark price, so no order could be validated.
    if((rules_.percent_up_atoms>0 || rules_.percent_down_atoms>0) && mark_.mark_atoms<=0){
        h.state=RunState::Warmup;h.reason="AWAITING_MARK_PRICE";return h;
    }
    if(rules_.percent_up_atoms>0 || rules_.percent_down_atoms>0){
        const auto mark_age=now_ns-mark_.receive_mono_ns;
        if(mark_age<0){h.state=RunState::NoNewOrders;h.reason="FUTURE_MARK_PRICE";return h;}
        if(mark_age>config_.mark_stale_ns){h.state=RunState::NoNewOrders;h.reason="STALE_MARK_PRICE";return h;}
    }
    h.features=features_.compute(book_,now_ns);
    if(!h.features.valid){h.state=RunState::NoNewOrders;h.reason="INVALID_FEATURES";return h;}
    h.state=RunState::Ready;h.reason="READY";return h;
}
} // namespace bem
