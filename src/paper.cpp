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
std::int64_t displayed(PaperSide side,std::int64_t price,const OrderBook& book) {
    const auto& levels=side==PaperSide::Buy?book.bids():book.asks();
    for(const auto& level:levels){
        if(level.price_ticks==price)return level.qty_steps;
        if(side==PaperSide::Buy?level.price_ticks<price:level.price_ticks>price)break;
    }
    return 0;
}
// Opposite quantity resting at or through our price. Without our order in the recorded
// book these quotes did not trade; with it, a non-post-only one would have hit us.
std::int64_t crossing(PaperSide side,std::int64_t price,const OrderBook& book) {
    std::int64_t total=0;
    if(side==PaperSide::Buy){
        for(const auto& level:book.asks()){if(level.price_ticks>price)break;total+=level.qty_steps;}
    }else{
        for(const auto& level:book.bids()){if(level.price_ticks<price)break;total+=level.qty_steps;}
    }
    return total;
}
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
bool PaperBroker::exposed(const PaperOrder& o) const noexcept {
    return o.state==PaperState::PendingAck || o.state==PaperState::Open ||
           o.state==PaperState::CancelPending;
}
bool PaperBroker::live(const PaperOrder& o) const noexcept {
    return o.acknowledged && (o.state==PaperState::Open || o.state==PaperState::CancelPending);
}
bool PaperBroker::crosses(PaperSide side,std::int64_t price,const OrderBook& book) const noexcept {
    if(book.bids().empty() || book.asks().empty())return true;
    return side==PaperSide::Buy ? price>=book.asks().front().price_ticks
                                : price<=book.bids().front().price_ticks;
}
// The public book does not reveal MBO queue position. This is an initial estimate,
// and only the optimistic model later reduces it when displayed size shrinks.
std::int64_t PaperBroker::queue_cap(const PaperOrder& o,const OrderBook& book) const {
    const auto shown=displayed(o.side,o.price_ticks,book);
    const auto permille=limits_.queue.queue_multiplier_permille;
    if(shown>std::numeric_limits<std::int64_t>::max()/permille)
        throw std::overflow_error("paper queue estimate overflow");
    return shown*permille/1000;
}
void PaperBroker::fill(PaperOrder& o,std::int64_t steps) {
    if(steps<=0)return;
    o.filled_steps+=steps;
    if(total_fill_steps_>std::numeric_limits<std::int64_t>::max()-steps)
        total_fill_steps_=std::numeric_limits<std::int64_t>::max();
    else total_fill_steps_+=steps;
    position_steps_+=o.side==PaperSide::Buy?steps:-steps;
    if(o.filled_steps==o.quantity_steps)o.state=PaperState::Filled;
}
std::uint64_t PaperBroker::submit(PaperSide side,std::int64_t price,std::int64_t qty,
                                  const MarketEngine& market,std::int64_t now) {
    const auto health=market.health(now);
    if(health.state!=RunState::Ready)
        throw std::runtime_error("paper order blocked by market health: "+health.reason);
    if(qty<=0 || qty>limits_.max_order_steps)throw std::invalid_argument("paper quantity outside limits");
    if(crosses(side,price,market.book()))throw std::invalid_argument("post-only quote would cross");
    if(orders_.size()>=limits_.max_history)throw std::runtime_error("paper order history full");
    std::size_t open=0;
    std::int64_t pending_buys=0,pending_sells=0;
    for(const auto& o:orders_)if(exposed(o)){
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
    o.id=next_id_++;o.side=side;o.price_ticks=price;o.quantity_steps=qty;o.submit_ns=now;
    o.queue_ahead_steps=queue_cap(o,market.book());
    o.ack_due_ns=due(now,limits_.ack_latency_ns);
    orders_.push_back(o);
    return o.id;
}
bool PaperBroker::cancel(std::uint64_t id,std::int64_t now) {
    for(auto& o:orders_)if(o.id==id){
        if(!exposed(o) || o.state==PaperState::CancelPending)return false;
        if(now<o.submit_ns)throw std::invalid_argument("cancel precedes paper submit");
        o.state=PaperState::CancelPending;
        o.cancel_due_ns=std::max(due(now,limits_.cancel_latency_ns),o.ack_due_ns);
        return true;
    }
    return false;
}
std::size_t PaperBroker::cancel_all(std::int64_t now) {
    std::size_t requested=0;
    for(const auto& o:orders_)
        if(exposed(o) && o.state!=PaperState::CancelPending && cancel(o.id,now))++requested;
    return requested;
}
void PaperBroker::advance(std::int64_t now,const MarketEngine& market) {
    if(now<=0)throw std::invalid_argument("invalid paper clock");
    const auto& book=market.book();
    for(auto& o:orders_) {
        if(!exposed(o))continue;
        if(!o.acknowledged && now>=o.ack_due_ns){
            // Only exchange-side checks decide the ACK; stale local data does not reject.
            if(book.state()==DataState::Synced){
                if(crosses(o.side,o.price_ticks,book)){
                    o.state=PaperState::Rejected;o.reject_reason="GTX post-only would cross at ACK";continue;
                }
                if(limits_.queue.advance_on_book_shrink)
                    o.queue_ahead_steps=std::min(o.queue_ahead_steps,queue_cap(o,book));
            }else o.ack_book_unknown=true;
            if(market.mark_price().mark_atoms>0){
                auto percent=market.rules().check_percent_price(o.side==PaperSide::Buy,o.price_ticks,
                                                                market.mark_price().mark_atoms);
                if(!percent.empty()){o.state=PaperState::Rejected;o.reject_reason=std::move(percent);continue;}
            }
            o.acknowledged=true;
            if(o.state==PaperState::PendingAck)o.state=PaperState::Open;
        }
        if(o.state==PaperState::CancelPending && now>=o.cancel_due_ns)
            o.state=PaperState::Canceled;
    }
}
void PaperBroker::on_book(const MarketEngine& market,std::int64_t now) {
    advance(now,market);
    const auto& book=market.book();
    if(book.state()!=DataState::Synced)return;
    for(auto& o:orders_) {
        if(!exposed(o))continue;
        if(limits_.queue.advance_on_book_shrink)
            o.queue_ahead_steps=std::min(o.queue_ahead_steps,queue_cap(o,book));
        if(!live(o) || now<o.ack_due_ns || !limits_.queue.fill_on_book_cross)continue;
        // Credit only crossing quantity not seen before, so a quote resting across
        // several book updates fills once.
        const auto across=crossing(o.side,o.price_ticks,book);
        if(across<=o.cross_credited_steps)continue;
        const auto fresh=across-o.cross_credited_steps;
        o.cross_credited_steps=across;o.book_cross=true;
        fill(o,std::min(fresh,o.quantity_steps-o.filled_steps));
    }
}
void PaperBroker::on_trade(const AggTrade& trade,const MarketEngine& market) {
    advance(trade.receive_mono_ns,market);
    if(trade.id==0 || trade.id<=last_trade_id_ || trade.qty_steps<=0 || trade.price_ticks<=0)return;
    last_trade_id_=trade.id;
    for(auto& o:orders_) {
        if(!live(o) || trade.receive_mono_ns<o.ack_due_ns)continue;
        // A resting bid is hit by sell aggressors (buyer is maker) and vice versa.
        const bool buy=o.side==PaperSide::Buy;
        if(buy!=trade.buyer_is_maker)continue;
        const auto remaining=o.quantity_steps-o.filled_steps;
        // Price priority: a print beyond our limit means our whole level traded first.
        if(buy?trade.price_ticks<o.price_ticks:trade.price_ticks>o.price_ticks){
            o.trade_through=true;o.queue_ahead_steps=0;fill(o,remaining);
            break;
        }
        if(trade.price_ticks!=o.price_ticks)continue;
        const auto traded=limits_.queue.consume_normal_qty?trade.normal_qty_steps:trade.qty_steps;
        const auto consumed=std::min(o.queue_ahead_steps,traded);
        o.queue_ahead_steps-=consumed;
        fill(o,std::min(remaining,traded-consumed));
        // With one order per side, a trade cannot be allocated twice.
        break;
    }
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
} // namespace bem
