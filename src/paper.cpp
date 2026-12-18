#include "bem/paper.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace bem {
namespace {
std::int64_t due(std::int64_t now, std::int64_t delay) {
    if(now<=0 || delay<0 || now>std::numeric_limits<std::int64_t>::max()-delay)
        throw std::invalid_argument("invalid paper clock or delay");
    return now+delay;
}
// The top of book is fresher than L2 whenever a bookTicker reported a later update.
bool top_ahead(const MarketEngine& m) noexcept {
    return m.top().valid() && m.top().update_id>m.book().last_update_id();
}
std::int64_t displayed(PaperSide side,std::int64_t price,const MarketEngine& m) {
    const auto& top=m.top();
    if(top_ahead(m)){
        if(side==PaperSide::Buy && price==top.bid_ticks)return top.bid_steps;
        if(side==PaperSide::Sell && price==top.ask_ticks)return top.ask_steps;
    }
    const auto& levels=side==PaperSide::Buy?m.book().bids():m.book().asks();
    for(const auto& level:levels){
        if(level.price_ticks==price)return level.qty_steps;
        if(side==PaperSide::Buy?level.price_ticks<price:level.price_ticks>price)break;
    }
    return 0;
}
// Opposite quantity resting at or through our price. Without our order in the recorded
// book these quotes did not trade; with it, a non-post-only one would have hit us.
std::int64_t crossing(PaperSide side,std::int64_t price,const MarketEngine& m) {
    std::int64_t total=0;
    if(side==PaperSide::Buy){
        for(const auto& level:m.book().asks()){if(level.price_ticks>price)break;total+=level.qty_steps;}
    }else{
        for(const auto& level:m.book().bids()){if(level.price_ticks<price)break;total+=level.qty_steps;}
    }
    const auto& top=m.top();
    if(top_ahead(m)){
        if(side==PaperSide::Buy && top.ask_ticks<=price)total=std::max(total,top.ask_steps);
        if(side==PaperSide::Sell && top.bid_ticks>=price)total=std::max(total,top.bid_steps);
    }
    return total;
}
bool crosses(PaperSide side,std::int64_t price,const MarketEngine& m) noexcept {
    const auto best_opposite=best_price(side==PaperSide::Buy?PaperSide::Sell:PaperSide::Buy,m);
    if(best_opposite<=0)return true;
    return side==PaperSide::Buy?price>=best_opposite:price<=best_opposite;
}
}
std::int64_t best_price(PaperSide side,const MarketEngine& m) noexcept {
    const auto& top=m.top();
    if(top.valid())return side==PaperSide::Buy?top.bid_ticks:top.ask_ticks;
    const auto& levels=side==PaperSide::Buy?m.book().bids():m.book().asks();
    return levels.empty()?0:levels.front().price_ticks;
}
PaperBroker::PaperBroker(PaperLimits limits):limits_(limits) {
    if(limits_.max_abs_position_steps<=0 || limits_.max_order_steps<=0 ||
       limits_.max_order_steps>limits_.max_abs_position_steps ||
       limits_.max_abs_position_steps>std::numeric_limits<std::int64_t>::max()/4 ||
       limits_.ack_latency_ns<0 || limits_.cancel_latency_ns<0 || limits_.max_history==0 ||
       limits_.queue.queue_multiplier_permille<=0)
        throw std::invalid_argument("invalid paper limits");
    orders_.reserve(std::min<std::size_t>(limits_.max_history,4096));
}
bool PaperBroker::exposed(const PaperOrder& o) noexcept {
    return o.state==PaperState::PendingAck || o.state==PaperState::Open ||
           o.state==PaperState::CancelPending;
}
bool PaperBroker::live(const PaperOrder& o) const noexcept {
    return o.arrived && (o.state==PaperState::PendingAck || o.state==PaperState::Open ||
                         o.state==PaperState::CancelPending);
}
// The public book does not reveal MBO queue position. This is an initial estimate,
// and only models that advance on shrinking levels later reduce it.
std::int64_t PaperBroker::queue_cap(const PaperOrder& o,const MarketEngine& market) const {
    const auto shown=displayed(o.side,o.price_ticks,market);
    const auto permille=limits_.queue.queue_multiplier_permille;
    if(shown>std::numeric_limits<std::int64_t>::max()/permille)
        throw std::overflow_error("paper queue estimate overflow");
    return shown*permille/1000;
}
void PaperBroker::fill(PaperOrder& o,std::int64_t steps,std::int64_t now,std::int64_t event_ns,FillType type) {
    if(steps<=0)return;
    const auto previous=position_steps_;
    const auto signed_steps=o.side==PaperSide::Buy?steps:-steps;
    if(o.reduce_only){
        if(previous==0 || (previous>0 && signed_steps>0) || (previous<0 && signed_steps<0)){
            o.state=PaperState::Canceled;return;
        }
        steps=std::min(steps,previous>0?previous:-previous);
    }
    o.filled_steps+=steps;
    if(total_fill_steps_>std::numeric_limits<std::int64_t>::max()-steps)
        total_fill_steps_=std::numeric_limits<std::int64_t>::max();
    else total_fill_steps_+=steps;
    const auto change=o.side==PaperSide::Buy?steps:-steps;
    position_steps_+=change;
    if(previous==0 || (previous>0)==(change>0))
        position_entry_ticks_=(position_entry_ticks_*static_cast<double>(std::abs(previous))+
                               static_cast<double>(o.price_ticks)*static_cast<double>(steps))/
                              static_cast<double>(std::abs(position_steps_));
    else if(position_steps_==0)position_entry_ticks_=0;
    else if((previous>0)!=(position_steps_>0))position_entry_ticks_=static_cast<double>(o.price_ticks);
    fills_.push_back({o.id,o.side,type,now,event_ns>0?event_ns:now,o.price_ticks,steps});
    if(o.filled_steps==o.quantity_steps)o.state=PaperState::Filled;
    else if(o.reduce_only && position_steps_==0)o.state=PaperState::Canceled;
}
std::uint64_t PaperBroker::submit(PaperSide side,std::int64_t price,std::int64_t qty,
                                  const MarketEngine& market,std::int64_t now,bool reduce_only) {
    const auto health=market.health(now);
    if(health.state!=RunState::Ready)
        throw std::runtime_error("paper order blocked by market health: "+health.reason);
    if(qty<=0 || qty>limits_.max_order_steps)throw std::invalid_argument("paper quantity outside limits");
    if(reduce_only && (position_steps_==0 || qty>(position_steps_>0?position_steps_:-position_steps_) ||
       (position_steps_>0?side!=PaperSide::Sell:side!=PaperSide::Buy)))
        throw std::runtime_error("reduce-only order must decrease known position");
    if(crosses(side,price,market))throw std::invalid_argument("post-only quote would cross");
    if(orders_.size()>=limits_.max_history)throw std::runtime_error("paper order history full");
    std::size_t open=0;
    std::int64_t pending_buys=0,pending_sells=0;
    for(const auto i:exposed_){
        const auto& o=orders_[i];
        ++open;
        if(o.side==side)throw std::runtime_error("one active paper order per side");
        if((side==PaperSide::Buy && price>=o.price_ticks) ||
           (side==PaperSide::Sell && price<=o.price_ticks))
            throw std::runtime_error("paper quotes would self-cross");
        if(o.side==PaperSide::Buy)pending_buys+=o.quantity_steps-o.filled_steps;
        else pending_sells+=o.quantity_steps-o.filled_steps;
    }
    const auto rule=market.rules().check_limit_order(side==PaperSide::Buy,price,qty,
                                                     market.mark_price().mark_atoms,open);
    if(!rule.empty())throw std::invalid_argument("exchange rule: "+rule);
    if(side==PaperSide::Buy)pending_buys+=qty;else pending_sells+=qty;
    if(position_steps_+pending_buys>limits_.max_abs_position_steps ||
       position_steps_-pending_sells< -limits_.max_abs_position_steps)
        throw std::runtime_error("paper worst-case position limit");
    PaperOrder o;
    o.side=side;o.price_ticks=price;o.quantity_steps=qty;o.submit_ns=now;o.reduce_only=reduce_only;
    o.queue_ahead_steps=o.queue_at_submit_steps=queue_cap(o,market);
    o.displayed_at_submit_steps=displayed(side,price,market);
    o.microprice_bps_at_submit=health.features.microprice_offset_bps;
    o.obi_l1_at_submit=health.features.obi[0];
    o.ofi_250ms_at_submit_steps=health.features.ofi_steps[1];
    o.arrival_ns=due(now,limits_.ack_latency_ns/2);
    o.ack_due_ns=due(now,limits_.ack_latency_ns);
    o.id=next_id_++;
    orders_.push_back(o);
    exposed_.push_back(orders_.size()-1);
    return o.id;
}
std::uint64_t PaperBroker::flatten(const MarketEngine& market,std::int64_t now){
    if(market.health(now).state!=RunState::Ready)throw std::runtime_error("flatten blocked by market health");
    if(position_steps_==0)throw std::runtime_error("nothing to flatten");
    if(!exposed_.empty())throw std::runtime_error("flatten blocked by in-flight orders");
    if(orders_.size()>=limits_.max_history)throw std::runtime_error("paper order history full");
    const auto& rules=market.rules();
    if(!rules.market_order || !rules.unknown_filters.empty())
        throw std::runtime_error("MARKET order capability unavailable");
    const auto side=position_steps_>0?PaperSide::Sell:PaperSide::Buy;
    const auto qty=position_steps_>0?position_steps_:-position_steps_;
    const auto& top=market.top();
    const auto price=side==PaperSide::Sell?top.bid_ticks:top.ask_ticks;
    const auto shown=side==PaperSide::Sell?top.bid_steps:top.ask_steps;
    if(!top.valid() || price<=0 || shown<qty)
        throw std::runtime_error("insufficient displayed top liquidity for paper flatten");
    const auto qty_atoms=market.grid().qty_atoms(qty);
    if((rules.market_step_atoms>0 && qty_atoms%rules.market_step_atoms!=0) ||
       (rules.market_min_qty_atoms>0 && qty_atoms<rules.market_min_qty_atoms) ||
       (rules.market_max_qty_atoms>0 && qty_atoms>rules.market_max_qty_atoms))
        throw std::runtime_error("paper flatten violates MARKET_LOT_SIZE");
    PaperOrder o;
    o.id=next_id_++;o.side=side;o.price_ticks=price;o.quantity_steps=qty;
    o.submit_ns=o.arrival_ns=o.ack_due_ns=now;o.arrived=o.acknowledged=o.reduce_only=true;
    o.state=PaperState::Open;
    orders_.push_back(o);
    fill(orders_.back(),qty,now,now,FillType::Taker);
    return o.id;
}
const PaperOrder* PaperBroker::active(PaperSide side) const noexcept {
    for(const auto i:exposed_)if(orders_[i].side==side)return &orders_[i];
    return nullptr;
}
void PaperBroker::prune() noexcept {
    std::erase_if(exposed_,[this](std::size_t i){return !exposed(orders_[i]);});
}
bool PaperBroker::cancel(std::uint64_t id,std::int64_t now) {
    // Orders are kept in id order.
    const auto it=std::lower_bound(orders_.begin(),orders_.end(),id,
                                   [](const PaperOrder& o,std::uint64_t v){return o.id<v;});
    if(it==orders_.end() || it->id!=id)return false;
    auto& o=*it;
    if(!exposed(o) || o.state==PaperState::CancelPending)return false;
    if(now<o.submit_ns)throw std::invalid_argument("cancel precedes paper submit");
    o.state=PaperState::CancelPending;
    o.cancel_due_ns=std::max(due(now,limits_.cancel_latency_ns),o.ack_due_ns);
    return true;
}
std::size_t PaperBroker::cancel_all(std::int64_t now) {
    std::size_t requested=0;
    for(const auto i:exposed_){
        const auto& o=orders_[i];
        if(o.state!=PaperState::CancelPending && cancel(o.id,now))++requested;
    }
    return requested;
}
void PaperBroker::advance(std::int64_t now,const MarketEngine& market) {
    if(now<=0)throw std::invalid_argument("invalid paper clock");
    for(const auto i:exposed_) {
        auto& o=orders_[i];
        if(!o.arrived && now>=o.arrival_ns){
            // The exchange decides GTX at arrival, using the preceding known book.
            // The ACK only tells the local strategy about that decision later.
            o.arrived=true;
            if(market.book().state()==DataState::Synced){
                if(crosses(o.side,o.price_ticks,market)){
                    o.state=PaperState::Rejected;o.reject_reason="GTX post-only would cross at arrival";
                    continue;
                }
                if(limits_.queue.advance_on_book_shrink)
                    o.queue_ahead_steps=std::min(o.queue_ahead_steps,queue_cap(o,market));
            }else o.arrival_book_unknown=true;
            if(market.mark_price().mark_atoms>0){
                auto percent=market.rules().check_percent_price(o.side==PaperSide::Buy,o.price_ticks,
                                                                market.mark_price().mark_atoms);
                if(!percent.empty()){
                    o.state=PaperState::Rejected;o.reject_reason=std::move(percent);continue;
                }
            }
        }
        if(!o.acknowledged && now>=o.ack_due_ns){
            o.ack_book_unknown=o.arrival_book_unknown;
            o.acknowledged=true;o.queue_at_ack_steps=o.queue_ahead_steps;
            if(o.state==PaperState::PendingAck)o.state=PaperState::Open;
        }
        if(o.state==PaperState::CancelPending && now>=o.cancel_due_ns){
            o.state=PaperState::Canceled;
            canceled_by_due_.emplace(o.cancel_due_ns,i);
        }
    }
    prune();
}
void PaperBroker::on_book(const MarketEngine& market,std::int64_t now,std::int64_t event_ns) {
    advance(now,market);
    if(market.book().state()!=DataState::Synced)return;
    for(const auto i:exposed_) {
        auto& o=orders_[i];
        if(limits_.queue.advance_on_book_shrink)
            o.queue_ahead_steps=std::min(o.queue_ahead_steps,queue_cap(o,market));
        const bool after_arrival=event_ns>0?event_ns>=o.arrival_ns:now>=o.arrival_ns;
        if(!live(o) || !after_arrival || !limits_.queue.fill_on_book_cross)continue;
        // Credit only crossing quantity not seen before, so a quote resting across
        // several book updates fills once.
        const auto across=crossing(o.side,o.price_ticks,market);
        if(across<=o.cross_credited_steps)continue;
        const auto fresh=across-o.cross_credited_steps;
        o.cross_credited_steps=across;o.book_cross=true;
        fill(o,std::min(fresh,o.quantity_steps-o.filled_steps),now,event_ns,FillType::Cross);
    }
    prune();
}
void PaperBroker::on_trade(const AggTrade& trade,const MarketEngine& market) {
    advance(trade.receive_mono_ns,market);
    if(trade.id==0 || trade.id<=last_trade_id_ || trade.qty_steps<=0 || trade.price_ticks<=0)return;
    last_trade_id_=trade.id;
    const auto event_ns=trade.event_mono_ns>0?trade.event_mono_ns:trade.receive_mono_ns;
    const auto match=[&](PaperOrder& o){
        // aggTrade arrives ~150ms after the trade; with the trade time aligned to the local
        // clock, only trades executed after our order reached the exchange can touch it.
        if(!o.arrived || o.state==PaperState::Rejected || event_ns<o.arrival_ns ||
           (o.cancel_due_ns>0 && event_ns>=o.cancel_due_ns) ||
           o.filled_steps==o.quantity_steps)return false;
        if(!live(o) && o.state!=PaperState::Canceled)return false;
        // A resting bid is hit by sell aggressors (buyer is maker) and vice versa.
        const bool buy=o.side==PaperSide::Buy;
        if(buy!=trade.buyer_is_maker)return false;
        const auto remaining=o.quantity_steps-o.filled_steps;
        // Price priority: a print beyond our limit means our whole level traded first.
        if(buy?trade.price_ticks<o.price_ticks:trade.price_ticks>o.price_ticks){
            o.trade_through=true;o.queue_ahead_steps=0;
            if(o.state==PaperState::Canceled)++late_fills_;
            fill(o,remaining,trade.receive_mono_ns,trade.event_mono_ns,FillType::Through);
            return true;
        }
        if(trade.price_ticks!=o.price_ticks)return false;
        const auto traded=limits_.queue.consume_normal_qty?trade.normal_qty_steps:trade.qty_steps;
        const auto consumed=std::min(o.queue_ahead_steps,traded);
        o.queue_ahead_steps-=consumed;
        const auto filled=std::min(remaining,traded-consumed);
        if(filled>0 && o.state==PaperState::Canceled)++late_fills_;
        fill(o,filled,trade.receive_mono_ns,trade.event_mono_ns,FillType::Queue);
        // With one order per side, a trade cannot be allocated twice.
        return true;
    };
    // Canceled intervals are indexed by their effective exchange time. Normal trade
    // processing stays O(active orders); only genuinely late prints inspect old orders.
    bool consumed=false;
    for(const auto i:exposed_)if(match(orders_[i])){consumed=true;break;}
    if(!consumed)for(auto it=canceled_by_due_.upper_bound(event_ns);it!=canceled_by_due_.end();++it)
        if(match(orders_[it->second]))break;
    prune();
}
std::string_view paper_state_name(PaperState s) noexcept {
    switch(s){
    case PaperState::PendingAck:return "PENDING_ACK";
    case PaperState::Open:return "OPEN";
    case PaperState::CancelPending:return "CANCEL_PENDING";
    case PaperState::Filled:return "FILLED";
    case PaperState::Canceled:return "CANCELED";
    case PaperState::Rejected:return "REJECTED";
    }
    return "UNKNOWN";
}
std::string_view fill_type_name(FillType t) noexcept {
    switch(t){
    case FillType::Queue:return "queue";
    case FillType::Through:return "through";
    case FillType::Cross:return "cross";
    case FillType::Taker:return "taker";
    }
    return "unknown";
}
} // namespace bem
