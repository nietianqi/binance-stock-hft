#include "bem/strategy.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace bem {
std::int64_t net_profit_exit_ticks(std::int64_t entry_atoms,std::int64_t tick_atoms,
                                   std::int64_t entry_fee_rate_atoms,
                                   std::int64_t exit_fee_rate_atoms,
                                   std::int64_t target_bps,bool long_position){
    constexpr auto scale=kAtomScale;
    if(entry_atoms<=0||tick_atoms<=0||entry_fee_rate_atoms<0||exit_fee_rate_atoms<0||
       entry_fee_rate_atoms>=scale||exit_fee_rate_atoms>=scale||target_bps<=0||target_bps>=10'000)
        throw std::invalid_argument("invalid net profit exit inputs");
    const auto target_rate=target_bps*(scale/10'000);
    if(entry_fee_rate_atoms+target_rate>=scale)
        throw std::invalid_argument("net profit exit exceeds entry proceeds");
    const auto maximum=std::numeric_limits<std::int64_t>::max()/tick_atoms;
    if(maximum<1)throw std::invalid_argument("invalid profit exit grid");
    const auto qualifies=[&](std::int64_t ticks){
        const auto price=ticks*tick_atoms;
        return long_position
            ? compare_products(price,scale-exit_fee_rate_atoms,
                               entry_atoms,scale+entry_fee_rate_atoms+target_rate)>=0
            : compare_products(entry_atoms,scale-entry_fee_rate_atoms-target_rate,
                               price,scale+exit_fee_rate_atoms)>=0;
    };
    if(long_position){
        if(!qualifies(maximum))throw std::out_of_range("profit exit price outside grid");
        std::int64_t low=1,high=maximum;
        while(low<high){
            const auto middle=low+(high-low)/2;
            if(qualifies(middle))high=middle;else low=middle+1;
        }
        return low;
    }
    if(!qualifies(1))throw std::out_of_range("profit exit price below grid");
    std::int64_t low=1,high=maximum;
    while(low<high){
        const auto middle=low+(high-low+1)/2;
        if(qualifies(middle))low=middle;else high=middle-1;
    }
    return low;
}
TouchQuoter::TouchQuoter(TouchQuoterConfig config):config_(config) {
    if(config_.qty_steps<=0 || config_.max_abs_position_steps<config_.qty_steps || config_.requote_ticks<=0 ||
       config_.min_order_age_ns<0 || config_.order_ttl_ns<=0 || config_.ofi_window>=kFlowWindowsNs.size() ||
       !std::isfinite(config_.gate_entry) || !std::isfinite(config_.gate_exit) ||
       config_.gate_entry+config_.gate_exit<0 || config_.max_new_orders_per_minute_per_side==0 ||
       config_.max_hold_ns<=0 || config_.stop_ticks<=0 ||
       config_.min_net_exit_bps<0 || config_.min_net_exit_bps>=10'000)
        throw std::invalid_argument("invalid touch quoter configuration");
}
double TouchQuoter::signal(PaperSide side,const Features& f) const noexcept {
    const double sign=side==PaperSide::Buy?1.0:-1.0;
    switch(config_.gate){
    case TouchQuoterConfig::Gate::None:break;
    case TouchQuoterConfig::Gate::Microprice:return sign*f.microprice_offset_bps;
    case TouchQuoterConfig::Gate::Ofi:return sign*static_cast<double>(f.ofi_steps[config_.ofi_window]);
    }
    return std::numeric_limits<double>::infinity();
}
void TouchQuoter::on_market(const StrategyContext& c,std::vector<OrderIntent>& out) {
    const bool profit_exit=config_.min_net_exit_bps>0;
    const bool ready=c.health.state==RunState::Ready &&
        !(config_.gate==TouchQuoterConfig::Gate::Ofi && c.health.features.flow_truncated);
    if(c.position_steps==0){
        position_since_ns_=0;emergency_latched_=false;last_flatten_attempt_ns_=0;
    }else if(last_position_steps_==0 || (last_position_steps_>0)!=(c.position_steps>0)){
        position_since_ns_=c.now_ns;
    }
    last_position_steps_=c.position_steps;
    bool stop=false,timeout=false;
    if(c.position_steps!=0 && !profit_exit){
        timeout=position_since_ns_>0 && c.now_ns-position_since_ns_>=config_.max_hold_ns;
        const auto exit_price=best_price(c.position_steps>0?PaperSide::Buy:PaperSide::Sell,c.market);
        stop=exit_price>0 && c.position_entry_ticks>0 &&
            (c.position_steps>0?exit_price<=c.position_entry_ticks-config_.stop_ticks:
                                exit_price>=c.position_entry_ticks+config_.stop_ticks);
        emergency_latched_=emergency_latched_ || stop || timeout;
    }
    if(emergency_latched_ && !profit_exit){
        bool exposed=false;
        for(const auto side:{PaperSide::Buy,PaperSide::Sell}){
            const auto* own=c.active[side==PaperSide::Buy?0:1];
            if(!own)continue;
            exposed=true;
            if(own->state!=PaperState::CancelPending)
                out.push_back({OrderIntent::Action::Cancel,side,own->price_ticks,own->quantity_steps,
                               own->id,stop?"hard_stop":"hold_timeout"});
        }
        if(!exposed && (last_flatten_attempt_ns_==0 ||
           c.now_ns-last_flatten_attempt_ns_>=1'000'000'000LL)){
            last_flatten_attempt_ns_=c.now_ns;
            out.push_back({OrderIntent::Action::Flatten,c.position_steps>0?PaperSide::Sell:PaperSide::Buy,
                           0,c.position_steps>0?c.position_steps:-c.position_steps,0,
                           stop?"hard_stop":"hold_timeout",true});
        }
        return;
    }
    for(const auto side:{PaperSide::Buy,PaperSide::Sell}){
        const bool buy=side==PaperSide::Buy;
        const PaperOrder* own=c.active[buy?0:1];
        const PaperOrder* other=c.active[buy?1:0];
        if(own && own->state==PaperState::CancelPending)continue; // wait for the venue
        const auto cancel=[&](std::string_view why){
            out.push_back({OrderIntent::Action::Cancel,side,own->price_ticks,own->quantity_steps,own->id,why});
        };
        const bool closing=c.position_steps!=0 && buy==(c.position_steps<0);
        if(!ready && !(profit_exit&&closing)){
            if(own)cancel("health");
            continue;
        }
        if(c.position_steps!=0){
            if(!closing){if(own)cancel("inventory");continue;}
            const auto remaining=c.position_steps>0?c.position_steps:-c.position_steps;
            const auto best=best_price(side,c.market);
            std::int64_t quote=best,target=0;
            if(profit_exit){
                if(c.position_entry_atoms<=0)continue;
                target=net_profit_exit_ticks(c.position_entry_atoms,c.market.grid().tick_atoms,
                    c.maker_fee_rate_atoms,c.maker_fee_rate_atoms,config_.min_net_exit_bps,
                    c.position_steps>0);
                const auto& top=c.market.top();
                quote=target;
                if(c.position_steps>0 && top.valid() && top.bid_ticks<std::numeric_limits<std::int64_t>::max())
                    quote=std::max(quote,top.bid_ticks+1);
                if(c.position_steps<0 && top.valid() && top.ask_ticks>1)
                    quote=std::min(quote,top.ask_ticks-1);
            }
            if(own){
                if(!own->reduce_only || own->quantity_steps-own->filled_steps>remaining){
                    cancel("resize_exit");continue;
                }
                if(profit_exit){
                    const auto active_floor=net_profit_exit_ticks(c.position_entry_atoms,
                        c.market.grid().tick_atoms,c.maker_fee_rate_atoms,
                        c.existing_exit_fee_rate_atoms,config_.min_net_exit_bps,
                        c.position_steps>0);
                    if(c.position_steps>0?own->price_ticks<active_floor:own->price_ticks>active_floor)
                        cancel("profit_floor");
                    continue;
                }
                const auto age=c.now_ns-own->submit_ns;
                if(age>=config_.order_ttl_ns){cancel("exit_ttl");continue;}
                if(age>=config_.min_order_age_ns && best>0 &&
                   (buy?std::abs(best-own->price_ticks):std::abs(own->price_ticks-best))>=config_.requote_ticks)
                    cancel("exit_requote");
                continue;
            }
            if(other || quote<=0)continue;
            out.push_back({OrderIntent::Action::Place,side,quote,remaining,0,
                           profit_exit?"net_profit_exit":"exit",true});
            continue;
        }
        const bool enabled=buy?config_.buy:config_.sell;
        const bool room=buy?c.position_steps+config_.qty_steps<=config_.max_abs_position_steps
                           :c.position_steps-config_.qty_steps>=-config_.max_abs_position_steps;
        const auto gate=signal(side,c.health.features);
        const auto best=best_price(side,c.market);
        if(own){
            const auto age=c.now_ns-own->submit_ns;
            if(age>=config_.order_ttl_ns){cancel("ttl");continue;}
            if(!enabled || gate< -config_.gate_exit){
                if(age>=config_.min_order_age_ns)cancel("gate");
                continue;
            }
            if(age<config_.min_order_age_ns || best<=0)continue;
            // Positive: others quote a better price. Negative: the touch left our price.
            const auto off=buy?best-own->price_ticks:own->price_ticks-best;
            if(off>=config_.requote_ticks)cancel("behind_touch");
            else if(-off>=config_.requote_ticks)cancel("ahead_of_touch");
            continue;
        }
        if(!enabled || gate<config_.gate_entry ||
           (config_.gate!=TouchQuoterConfig::Gate::None && gate<=0) || !room || best<=0)continue;
        // A paper model may leave our opposite quote through the market; never cross it.
        if(other && (buy?best>=other->price_ticks:best<=other->price_ticks))continue;
        if(config_.live_managed_opening_orders){
            if(other||std::any_of(out.begin(),out.end(),[](const auto& intent){
                return intent.action==OrderIntent::Action::Place&&!intent.reduce_only;
            }))continue;
        }else{
            auto& recent=recent_places_[buy?0:1];
            while(!recent.empty() && c.now_ns-recent.front()>=60'000'000'000LL)recent.pop_front();
            if(recent.size()>=config_.max_new_orders_per_minute_per_side)continue;
            recent.push_back(c.now_ns);
        }
        out.push_back({OrderIntent::Action::Place,side,best,config_.qty_steps,0,"join"});
    }
}
std::string_view gate_name(TouchQuoterConfig::Gate gate) noexcept {
    switch(gate){
    case TouchQuoterConfig::Gate::None:return "none";
    case TouchQuoterConfig::Gate::Microprice:return "microprice";
    case TouchQuoterConfig::Gate::Ofi:return "ofi";
    }
    return "unknown";
}
} // namespace bem
