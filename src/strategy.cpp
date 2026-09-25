#include "bem/strategy.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>

namespace bem {
TouchQuoter::TouchQuoter(TouchQuoterConfig config):config_(config) {
    if(config_.qty_steps<=0 || config_.max_abs_position_steps<config_.qty_steps || config_.requote_ticks<=0 ||
       config_.min_order_age_ns<0 || config_.order_ttl_ns<=0 || config_.ofi_window>=kFlowWindowsNs.size() ||
       !std::isfinite(config_.gate_entry) || !std::isfinite(config_.gate_exit) ||
       config_.gate_entry+config_.gate_exit<0)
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
    const bool ready=c.health.state==RunState::Ready;
    for(const auto side:{PaperSide::Buy,PaperSide::Sell}){
        const bool buy=side==PaperSide::Buy;
        const PaperOrder* own=c.active[buy?0:1];
        const PaperOrder* other=c.active[buy?1:0];
        if(own && own->state==PaperState::CancelPending)continue; // wait for the venue
        const auto cancel=[&](std::string_view why){
            out.push_back({OrderIntent::Action::Cancel,side,own->price_ticks,own->quantity_steps,own->id,why});
        };
        if(!ready){if(own)cancel("health");continue;}
        const bool enabled=buy?config_.buy:config_.sell;
        const bool room=buy?c.position_steps+config_.qty_steps<=config_.max_abs_position_steps
                           :c.position_steps-config_.qty_steps>=-config_.max_abs_position_steps;
        const auto gate=signal(side,c.health.features);
        const auto best=best_price(side,c.market);
        if(own){
            if(!enabled || gate< -config_.gate_exit){cancel("gate");continue;}
            const auto age=c.now_ns-own->submit_ns;
            if(age>=config_.order_ttl_ns){cancel("ttl");continue;}
            if(age<config_.min_order_age_ns || best<=0)continue;
            // Positive: others quote a better price. Negative: the touch left our price.
            const auto off=buy?best-own->price_ticks:own->price_ticks-best;
            if(off>=config_.requote_ticks)cancel("behind_touch");
            else if(-off>=config_.requote_ticks)cancel("ahead_of_touch");
            continue;
        }
        if(!enabled || gate<config_.gate_entry || !room || best<=0)continue;
        // A paper model may leave our opposite quote through the market; never cross it.
        if(other && (buy?best>=other->price_ticks:best<=other->price_ticks))continue;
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
