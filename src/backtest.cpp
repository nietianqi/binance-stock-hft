#include "bem/backtest.hpp"
#include <algorithm>
#include <cmath>
#include <deque>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <tuple>

namespace bem {
namespace {
constexpr double kNaN=std::numeric_limits<double>::quiet_NaN();
struct Lane {
    std::unique_ptr<PaperBroker> broker;
    std::unique_ptr<TouchQuoter> strategy;
    std::map<std::uint64_t,std::string_view> cancel_reasons;
};
struct MidPoint { std::int64_t ns; double mid; }; // NaN while the top of book is unknown
struct Sample { std::int64_t ns; double mid; std::array<double,kStudySignals.size()> x; };
bool same(double a,double b) noexcept { return (std::isnan(a) && std::isnan(b)) || a==b; }
// Appends a change of the mid; times must not decrease.
void track(std::vector<MidPoint>& series,std::int64_t ns,double mid){
    if(series.empty()?!std::isnan(mid):!same(series.back().mid,mid))series.push_back({ns,mid});
}
// The mid in force at t: the last change at or before it.
double mid_at(const std::vector<MidPoint>& series,std::int64_t t) noexcept {
    const auto it=std::upper_bound(series.begin(),series.end(),t,[](std::int64_t v,const MidPoint& p){return v<p.ns;});
    return it==series.begin()?kNaN:std::prev(it)->mid;
}
double safe_ratio(double sum,double count) noexcept { return count>0?sum/count:kNaN; }
}
void FillStats::add(const PaperFill& f,const std::array<double,4>& markout,double fee) noexcept {
    const auto type=static_cast<std::size_t>(f.type);
    const auto qty_steps=static_cast<double>(f.qty_steps);
    ++fills[type];qty[type]+=f.qty_steps;
    notional_ticks+=static_cast<double>(f.price_ticks)*qty_steps;fee_ticks+=fee;
    for(std::size_t h=0;h<markout.size();++h){
        if(std::isnan(markout[h]))continue;
        markout_sum[type][h]+=markout[h]*qty_steps;markout_qty[type][h]+=f.qty_steps;
        marked_fee_ticks[h]+=fee;
    }
}
std::uint64_t FillStats::total_fills() const noexcept {
    std::uint64_t n=0;for(const auto v:fills)n+=v;
    return n;
}
std::int64_t FillStats::total_qty() const noexcept {
    std::int64_t n=0;for(const auto v:qty)n+=v;
    return n;
}
double FillStats::average_markout(std::size_t type,std::size_t horizon) const noexcept {
    return safe_ratio(markout_sum[type][horizon],static_cast<double>(markout_qty[type][horizon]));
}
double FillStats::average_markout(std::size_t horizon) const noexcept {
    double sum=0,n=0;
    for(std::size_t t=0;t<markout_sum.size();++t){sum+=markout_sum[t][horizon];n+=static_cast<double>(markout_qty[t][horizon]);}
    return safe_ratio(sum,n);
}
double FillStats::average_price() const noexcept { return safe_ratio(notional_ticks,static_cast<double>(total_qty())); }
double FillStats::average_fee() const noexcept { return safe_ratio(fee_ticks,static_cast<double>(total_qty())); }
double FillStats::marked_edge_ticks(std::size_t horizon) const noexcept {
    double marked_qty=0,marked_sum=0;
    for(std::size_t t=0;t<markout_sum.size();++t){
        marked_qty+=static_cast<double>(markout_qty[t][horizon]);
        marked_sum+=markout_sum[t][horizon];
    }
    return marked_qty>0?marked_sum-marked_fee_ticks[horizon]:kNaN;
}
void SignalStats::add(double x,double y) noexcept {
    // Welford co-moments: stable over millions of samples.
    ++n;
    const double dx=x-mean_x;mean_x+=dx/static_cast<double>(n);
    const double dy=y-mean_y;mean_y+=dy/static_cast<double>(n);
    m2x+=dx*(x-mean_x);m2y+=dy*(y-mean_y);cxy+=dx*(y-mean_y);
    const std::size_t bucket=x<0?0:x==0?1:2;
    ++bucket_n[bucket];bucket_sum[bucket]+=y;
}
double SignalStats::ic() const noexcept {
    return n>1 && m2x>0 && m2y>0?cxy/std::sqrt(m2x*m2y):kNaN;
}
double SignalStats::bucket_mean(std::size_t bucket) const noexcept {
    return safe_ratio(bucket_sum[bucket],static_cast<double>(bucket_n[bucket]));
}
bool BacktestRecording::clean() const noexcept {
    return !summary.truncated_tail && !summary.awaiting_reconnect && summary.depth_resyncs==0 &&
           bbo_mismatches==0 && flow_overflows==0 && !exposure_unknown;
}
int BacktestReport::exit_code() const noexcept {
    bool clean=true,synced=false;
    for(const auto& r:recordings){
        clean=clean && r.clean() && std::all_of(r.model_comparable.begin(),r.model_comparable.end(),
                                               [](bool v){return v;});
        synced=synced || r.summary.synced_generations>0;
    }
    return !synced?2:clean?0:3;
}
BacktestReport run_backtest(const std::vector<std::string>& recordings,const std::string& symbol,
                            const BacktestConfig& config){
    if(recordings.empty())throw std::invalid_argument("backtest needs a recording");
    if(config.study_grid_ns<0)throw std::invalid_argument("invalid signal study grid");
    BacktestReport report;report.study.grid_ns=config.study_grid_ns;
    for(std::size_t m=0;m<kFillModels.size();++m)report.models[m].model=kFillModels[m];
    std::vector<OrderIntent> intents;
    for(std::size_t r=0;r<recordings.size();++r){
        const auto model_checkpoint=report.models;
        const auto study_checkpoint=report.study;
        const auto order_start=report.orders.size(),fill_start=report.fills.size();
        BacktestRecording rec;rec.path=recordings[r];
        std::array<Lane,4> lanes;
        // Mid changes on the exchange timeline (markouts) and on the receive timeline (study).
        std::vector<MidPoint> event_mids,receive_mids;
        std::deque<Sample> samples;
        std::int64_t timeline=0,end_ns=0,next_sample=0,utc_minus_mono=0;
        bool have_utc=false,quarantined=false;
        double last_mid=kNaN;
        const auto sample_at=[&](const MarketEngine& market,std::int64_t t){
            const auto health=market.health(t);
            const auto& top=market.top();
            if(health.state!=RunState::Ready || !health.features.valid || !top.valid())return false;
            const auto& f=health.features;
            const double mid=(static_cast<double>(top.bid_ticks)+static_cast<double>(top.ask_ticks))/2.0;
            samples.push_back({t,mid,{f.microprice_offset_bps,f.obi[0],
                static_cast<double>(f.ofi_steps[0]),static_cast<double>(f.ofi_steps[1]),
                static_cast<double>(f.ofi_steps[2]),static_cast<double>(f.ofi_steps[3]),
                f.trade_imbalance[1],f.trade_imbalance[3]}});
            ++report.study.samples;
            return true;
        };
        const auto finish_samples=[&](std::int64_t through){
            while(!samples.empty() && samples.front().ns+5'000'000'000LL<=through){
                const auto s=samples.front();samples.pop_front();
                for(std::size_t h=0;h<kMarkoutHorizonsNs.size();++h){
                    const auto later=mid_at(receive_mids,s.ns+kMarkoutHorizonsNs[h]);
                    if(std::isnan(later))continue;
                    for(std::size_t k=0;k<s.x.size();++k)report.study.stats[k][h].add(s.x[k],later-s.mid);
                }
            }
        };
        RecordingPlayer player(recordings[r],symbol,config.adjust_engine);
        rec.summary=player.run(
            // Resolve what fell due before this record against the preceding book.
            [&](const MarketEngine& market,std::int64_t now){
                if(quarantined)return;
                if(config.study_grid_ns>0 && next_sample>0){
                    while(next_sample<now){
                        if(!sample_at(market,next_sample)){
                            // Without a new market record a stale state cannot recover.
                            const auto steps=(now-next_sample+config.study_grid_ns-1)/config.study_grid_ns;
                            next_sample+=steps*config.study_grid_ns;
                            break;
                        }
                        next_sample+=config.study_grid_ns;
                    }
                }
                for(auto& lane:lanes)if(lane.broker)lane.broker->advance(now,market);
            },
            [&](const MarketEngine& market,const PlayerEvent& ev){
                ++rec.events;end_ns=ev.now_ns;
                if(rec.first_event_ns==0)rec.first_event_ns=ev.now_ns;
                rec.last_event_ns=ev.now_ns;
                if(ev.invalidated || ev.boundary){
                    for(const auto& lane:lanes)if(lane.broker &&
                       (lane.broker->position_steps()!=0 || lane.broker->active(PaperSide::Buy) ||
                        lane.broker->active(PaperSide::Sell)))rec.exposure_unknown=true;
                    if(ev.invalidated || rec.exposure_unknown)quarantined=true;
                }
                if(quarantined)return;
                if(ev.record->receive_utc_ns>0){
                    utc_minus_mono=ev.record->receive_utc_ns-ev.record->receive_mono_ns;have_utc=true;
                }
                if(!lanes[0].broker){
                    auto strategy=config.strategy;
                    if(!config.qty.empty())
                        strategy.qty_steps=strategy.max_abs_position_steps=market.grid().qty_steps(config.qty);
                    if(!config.max_position.empty())strategy.max_abs_position_steps=market.grid().qty_steps(config.max_position);
                    for(std::size_t m=0;m<lanes.size();++m){
                        lanes[m].strategy=std::make_unique<TouchQuoter>(strategy);
                        lanes[m].broker=std::make_unique<PaperBroker>(PaperLimits{strategy.max_abs_position_steps,
                            strategy.max_abs_position_steps,config.ack_latency_ns,config.cancel_latency_ns,
                            std::numeric_limits<std::size_t>::max(),kFillModelQueues[m]});
                    }
                }
                for(auto& lane:lanes){
                    if(ev.trade)lane.broker->on_trade(*ev.trade,market);
                    if(ev.book_changed || ev.top_changed)lane.broker->on_book(market,ev.now_ns,ev.event_ns);
                    else lane.broker->advance(ev.now_ns,market);
                }
                const auto& top=market.top();
                const double mid=top.valid()?(static_cast<double>(top.bid_ticks)+static_cast<double>(top.ask_ticks))/2.0:kNaN;
                // Only mid changes move the exchange timeline (receive time for a snapshot or a
                // reset); streams disagree slightly on it, so it is kept monotonic.
                if(event_mids.empty()?!std::isnan(mid):!same(event_mids.back().mid,mid)){
                    timeline=std::max(timeline,ev.event_ns>0?ev.event_ns:ev.now_ns);
                    event_mids.push_back({timeline,mid});
                }
                track(receive_mids,ev.now_ns,mid);
                finish_samples(ev.now_ns);
                if(!std::isnan(mid))last_mid=mid;
                const auto health=market.health(ev.now_ns);
                if(config.study_grid_ns>0){
                    if(next_sample==0)next_sample=ev.now_ns;
                    if(next_sample<=ev.now_ns){
                        (void)sample_at(market,ev.now_ns);
                        next_sample=ev.now_ns+config.study_grid_ns;
                    }
                }
                for(std::size_t m=0;m<lanes.size();++m){
                    auto& lane=lanes[m];
                    intents.clear();
                    lane.strategy->on_market({market,health,ev.now_ns,lane.broker->position_steps(),
                                               {lane.broker->active(PaperSide::Buy),lane.broker->active(PaperSide::Sell)},
                                               lane.broker->position_entry_ticks()},intents);
                    for(const auto& intent:intents){
                        if(intent.action==OrderIntent::Action::Cancel){
                            if(lane.broker->cancel(intent.order_id,ev.now_ns))lane.cancel_reasons[intent.order_id]=intent.reason;
                            continue;
                        }
                        try{
                            if(intent.action==OrderIntent::Action::Flatten)(void)lane.broker->flatten(market,ev.now_ns);
                            else (void)lane.broker->submit(intent.side,intent.price_ticks,intent.qty_steps,market,
                                                           ev.now_ns,intent.reduce_only);
                        }
                        catch(const std::exception& e){++report.models[m].submit_refusals[e.what()];}
                    }
                }
            });
        rec.bbo_mismatches=player.engine()->bbo_mismatches();
        rec.flow_overflows=player.engine()->flow_overflows();rec.grid=player.engine()->grid();
        for(std::size_t m=0;m<lanes.size();++m)if(lanes[m].broker)
            rec.late_fills_by_model[m]=lanes[m].broker->late_fills();
        const auto within=[&](const std::vector<MidPoint>& series,std::int64_t t){return t>end_ns?kNaN:mid_at(series,t);};
        const auto session=[&](std::int64_t mono){return us_equity_session(have_utc?mono+utc_minus_mono:0);};
        for(const auto& s:samples){
            for(std::size_t h=0;h<kMarkoutHorizonsNs.size();++h){
                const auto later=within(receive_mids,s.ns+kMarkoutHorizonsNs[h]);
                if(std::isnan(later))continue;
                for(std::size_t k=0;k<s.x.size();++k)report.study.stats[k][h].add(s.x[k],later-s.mid);
            }
        }
        for(std::size_t m=0;m<lanes.size();++m){
            auto& summary=report.models[m];auto& lane=lanes[m];
            if(!lane.broker)continue;
            const auto position=lane.broker->position_steps();
            rec.ending_position_steps[m]=position;
            if(position!=0){
                ++summary.open_exposure_recordings;
                if(std::isnan(last_mid) || !player.engine()->top().valid())rec.exposure_unknown=true;
            }
            double recording_pnl=0;
            for(const auto& o:lane.broker->orders()){
                ++summary.orders;
                if(o.filled_steps>0)++summary.filled_orders;
                if(o.state==PaperState::Canceled)++summary.canceled;
                if(o.state==PaperState::Rejected)++summary.rejected;
                std::string_view reason;
                if(const auto it=lane.cancel_reasons.find(o.id);it!=lane.cancel_reasons.end()){
                    reason=it->second;++summary.cancel_requests[reason];
                }
                report.orders.push_back({summary.model,session(o.submit_ns),r,o,reason});
            }
            for(const auto& f:lane.broker->fills()){
                BacktestFill out{summary.model,session(f.event_ns),r,f};
                const double sign=f.side==PaperSide::Buy?1.0:-1.0;
                const double price=static_cast<double>(f.price_ticks),qty=static_cast<double>(f.qty_steps);
                for(std::size_t h=0;h<kMarkoutHorizonsNs.size();++h){
                    const auto later=within(event_mids,f.event_ns+kMarkoutHorizonsNs[h]);
                    out.markout_ticks[h]=std::isnan(later)?kNaN:sign*(later-price);
                }
                const auto next=std::upper_bound(event_mids.begin(),event_mids.end(),f.event_ns,
                    [](std::int64_t t,const MidPoint& p){return t<p.ns;});
                for(std::size_t h=0;h<kMidMoveHorizons.size();++h){
                    const auto available=static_cast<std::size_t>(event_mids.end()-next);
                    const auto n=kMidMoveHorizons[h];
                    const auto future=n<=available?std::next(next,static_cast<std::ptrdiff_t>(n-1)):event_mids.end();
                    out.mid_move_markout_ticks[h]=future==event_mids.end() || std::isnan(future->mid)?
                        kNaN:sign*(future->mid-price);
                }
                out.fee_ticks=(f.type==FillType::Taker?config.taker_fee_bps:config.fee_bps)*1e-4*price*qty;
                summary.all.add(f,out.markout_ticks,out.fee_ticks);
                summary.sessions[out.session].add(f,out.markout_ticks,out.fee_ticks);
                if(!std::isnan(last_mid))recording_pnl+=sign*(last_mid-price)*qty;
                report.fills.push_back(out);
            }
            summary.pnl_ticks+=recording_pnl;
            if(position!=0 && !std::isnan(last_mid)){
                const double unrealized=static_cast<double>(position)*
                    (last_mid-lane.broker->position_entry_ticks());
                summary.unrealized_pnl_ticks+=unrealized;
                summary.realized_pnl_ticks+=recording_pnl-unrealized;
                const auto& top=player.engine()->top();
                const auto closing_price=position>0?top.bid_ticks:top.ask_ticks;
                summary.liquidation_cost_ticks+=std::abs(static_cast<double>(position))*
                    std::abs(last_mid-static_cast<double>(closing_price));
                summary.terminal_taker_fee_ticks+=config.taker_fee_bps*1e-4*
                    static_cast<double>(closing_price)*std::abs(static_cast<double>(position));
            }else summary.realized_pnl_ticks+=recording_pnl;
        }
        for(std::size_t m=0;m<lanes.size();++m){
            rec.model_comparable[m]=rec.clean() && rec.late_fills_by_model[m]==0;
            if(rec.model_comparable[m])continue;
            report.models[m]=model_checkpoint[m];
            for(std::size_t i=order_start;i<report.orders.size();++i)
                if(report.orders[i].model==kFillModels[m])report.orders[i].comparable=false;
            for(std::size_t i=fill_start;i<report.fills.size();++i)
                if(report.fills[i].model==kFillModels[m])report.fills[i].comparable=false;
        }
        if(!rec.clean()){
            report.study=study_checkpoint;
        }
        report.recordings.push_back(std::move(rec));
    }
    return report;
}
void write_backtest_csv(const BacktestReport& report,const std::string& prefix){
    std::ofstream orders(prefix+"_orders.csv"),fills(prefix+"_fills.csv");
    if(!orders || !fills)throw std::runtime_error("cannot write backtest CSV");
    const auto number=[](std::ostream& out,double v){if(!std::isnan(v))out<<v;};
    // Per order: first fill, fees and quantity-weighted markouts over its fills.
    struct Aggregate {
        std::int64_t first_fill_ns{0};
        std::string_view first_fill_type;
        double fee_ticks{0};
        std::array<double,4> sum{};std::array<double,4> qty{};
    };
    std::map<std::tuple<std::string_view,std::size_t,std::uint64_t>,Aggregate> by_order;
    for(const auto& row:report.fills){
        auto& a=by_order[{row.model,row.recording,row.fill.order_id}];
        if(a.first_fill_type.empty()){a.first_fill_ns=row.fill.ns;a.first_fill_type=fill_type_name(row.fill.type);}
        a.fee_ticks+=row.fee_ticks;
        for(std::size_t h=0;h<row.markout_ticks.size();++h){
            if(std::isnan(row.markout_ticks[h]))continue;
            a.sum[h]+=row.markout_ticks[h]*static_cast<double>(row.fill.qty_steps);
            a.qty[h]+=static_cast<double>(row.fill.qty_steps);
        }
    }
    orders<<"model,recording,session,order_id,side,state,price_ticks,qty_steps,filled_steps,queue_at_submit_steps,"
            "queue_at_ack_steps,submit_ns,arrival_ns,ack_ns,first_fill_ns,first_fill_type,trade_through,book_cross,"
            "ack_book_unknown,cancel_reason,reject_reason,fee_ticks,reduce_only,displayed_at_submit_steps,"
            "microprice_bps_at_submit,obi_l1_at_submit,ofi_250ms_at_submit_steps";
    for(const auto name:kMarkoutNames)orders<<",markout_"<<name<<"_ticks";
    orders<<",comparable\n";
    for(const auto& row:report.orders){
        const auto& o=row.order;
        const auto it=by_order.find({row.model,row.recording,o.id});
        const Aggregate none;const auto& a=it==by_order.end()?none:it->second;
        orders<<row.model<<','<<row.recording<<','<<row.session<<','<<o.id<<','<<(o.side==PaperSide::Buy?"buy":"sell")<<','
              <<paper_state_name(o.state)<<','<<o.price_ticks<<','<<o.quantity_steps<<','<<o.filled_steps<<','
              <<o.queue_at_submit_steps<<',';
        if(o.acknowledged)orders<<o.queue_at_ack_steps;
        orders<<','<<o.submit_ns<<','<<o.arrival_ns<<',';
        if(o.acknowledged)orders<<o.ack_due_ns;
        orders<<',';
        if(a.first_fill_ns)orders<<a.first_fill_ns;
        orders<<','<<a.first_fill_type<<','<<o.trade_through<<','<<o.book_cross<<','<<o.ack_book_unknown<<','
              <<row.cancel_reason<<','<<o.reject_reason<<','<<a.fee_ticks<<','<<o.reduce_only<<','
              <<o.displayed_at_submit_steps<<','<<o.microprice_bps_at_submit<<','
              <<o.obi_l1_at_submit<<','<<o.ofi_250ms_at_submit_steps;
        for(std::size_t h=0;h<a.sum.size();++h){orders<<',';number(orders,safe_ratio(a.sum[h],a.qty[h]));}
        orders<<','<<row.comparable<<'\n';
    }
    fills<<"model,recording,session,order_id,side,type,ns,event_ns,price_ticks,qty_steps,fee_ticks";
    for(const auto name:kMarkoutNames)fills<<",markout_"<<name<<"_ticks";
    for(const auto n:kMidMoveHorizons)fills<<",markout_mid_move_"<<n<<"_ticks";
    fills<<",comparable\n";
    for(const auto& row:report.fills){
        const auto& f=row.fill;
        fills<<row.model<<','<<row.recording<<','<<row.session<<','<<f.order_id<<','<<(f.side==PaperSide::Buy?"buy":"sell")<<','
             <<fill_type_name(f.type)<<','<<f.ns<<','<<f.event_ns<<','<<f.price_ticks<<','<<f.qty_steps<<','<<row.fee_ticks;
        for(const auto v:row.markout_ticks){fills<<',';number(fills,v);}
        for(const auto v:row.mid_move_markout_ticks){fills<<',';number(fills,v);}
        fills<<','<<row.comparable<<'\n';
    }
    if(!orders || !fills)throw std::runtime_error("backtest CSV write failed");
}
} // namespace bem
