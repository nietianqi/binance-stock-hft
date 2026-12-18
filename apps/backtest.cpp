#include "bem/backtest.hpp"
#include "report_util.hpp"
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void value(double v){if(std::isnan(v))std::cout<<'-';else std::cout<<v;}
// Markouts per horizon in ticks and in bps of the average fill price; all types when type<0.
void markouts(std::string_view label,const bem::FillStats& s,int type){
    const auto at=[&](std::size_t h){return type<0?s.average_markout(h):s.average_markout(static_cast<std::size_t>(type),h);};
    std::cout<<"  markout "<<label<<" ticks";
    for(std::size_t h=0;h<bem::kMarkoutNames.size();++h){std::cout<<' '<<bem::kMarkoutNames[h]<<'=';value(at(h));}
    std::cout<<" bps";
    for(std::size_t h=0;h<bem::kMarkoutNames.size();++h){std::cout<<' '<<bem::kMarkoutNames[h]<<'=';value(at(h)/s.average_price()*1e4);}
    std::cout<<"\n";
}
std::string_view type_name(std::size_t t){return bem::fill_type_name(static_cast<bem::FillType>(t));}
}

int main(int argc,char** argv) {
    if(argc<3){
        std::cerr<<"usage: bem_backtest SYMBOL recording.bem [recording.bem ...] [--side=both|buy|sell] [--qty=DECIMAL]\n"
                   "       [--max-position=DECIMAL] [--gate=none|microprice|ofi] [--gate-entry=X] [--gate-exit=X] [--ofi-window=0-3]\n"
                   "       [--requote-ticks=1] [--min-age-ms=200] [--ttl-ms=60000] [--max-new-orders-per-minute=6]\n"
                   "       [--hold-ms=60000] [--stop-ticks=2] [--ack-ms=20] [--cancel-ms=20]\n"
                   "       [--fee-bps=X] [--taker-fee-bps=X] [--study-ms=100] [--liveness-ms=N] [--depth-lag-ms=N] [--stabilize-ms=N]\n"
                   "       [--csv=PREFIX]\n"
                   "Paper-only research baseline (docs/STRATEGY.md): quotes the touch under the conservative,\n"
                   "optimistic and stress fill models, reports fills by type and US session with mid markouts at\n"
                   "100ms/500ms/1s/5s, and studies the gate signals against later mid changes (--study-ms=0 skips\n"
                   "it). Not evidence of edge by itself.\n";
        return 64;
    }
    try{
        const std::string symbol=argv[1];
        std::vector<std::string> recordings;
        bem::BacktestConfig config;config.qty="1";
        auto& s=config.strategy;
        bem_app::EngineOverrides overrides;
        std::string csv;
        for(int i=2;i<argc;++i){
            const std::string_view arg=argv[i];
            if(!arg.starts_with("--")){recordings.emplace_back(arg);continue;}
            if(overrides.parse(arg))continue;
            const auto option=bem_app::split_option(arg);
            const auto name=option.first,text=option.second; // lambdas below capture these
            const auto ms=[&](std::int64_t lo,std::int64_t hi){return bem_app::parse_int(text,lo,hi,name)*1'000'000;};
            if(name=="side"){
                if(text!="both" && text!="buy" && text!="sell")throw std::invalid_argument("side must be both, buy or sell");
                s.buy=text!="sell";s.sell=text!="buy";
            }else if(name=="qty")config.qty=text;
            else if(name=="max-position")config.max_position=text;
            else if(name=="gate"){
                if(text=="none")s.gate=bem::TouchQuoterConfig::Gate::None;
                else if(text=="microprice")s.gate=bem::TouchQuoterConfig::Gate::Microprice;
                else if(text=="ofi")s.gate=bem::TouchQuoterConfig::Gate::Ofi;
                else throw std::invalid_argument("gate must be none, microprice or ofi");
            }else if(name=="gate-entry")s.gate_entry=bem_app::parse_double(text,-1e9,1e9,name);
            else if(name=="gate-exit")s.gate_exit=bem_app::parse_double(text,-1e9,1e9,name);
            else if(name=="ofi-window")
                s.ofi_window=static_cast<std::size_t>(
                    bem_app::parse_int(text,0,static_cast<std::int64_t>(bem::kFlowWindowsNs.size())-1,name));
            else if(name=="requote-ticks")s.requote_ticks=bem_app::parse_int(text,1,1'000'000,name);
            else if(name=="min-age-ms")s.min_order_age_ns=ms(0,3'600'000);
            else if(name=="ttl-ms")s.order_ttl_ns=ms(1,86'400'000);
            else if(name=="max-new-orders-per-minute")s.max_new_orders_per_minute_per_side=static_cast<std::uint32_t>(
                bem_app::parse_int(text,1,10'000,name));
            else if(name=="hold-ms")s.max_hold_ns=ms(1,86'400'000);
            else if(name=="stop-ticks")s.stop_ticks=bem_app::parse_int(text,1,1'000'000,name);
            else if(name=="ack-ms")config.ack_latency_ns=ms(0,3'600'000);
            else if(name=="cancel-ms")config.cancel_latency_ns=ms(0,3'600'000);
            else if(name=="fee-bps")config.fee_bps=bem_app::parse_double(text,-100,100,name);
            else if(name=="taker-fee-bps")config.taker_fee_bps=bem_app::parse_double(text,0,100,name);
            else if(name=="study-ms")config.study_grid_ns=ms(0,3'600'000);
            else if(name=="csv")csv=text;
            else throw std::invalid_argument("unknown option "+std::string(arg));
        }
        if(recordings.empty())throw std::invalid_argument("no recording given");
        config.adjust_engine=overrides.adjust();
        const auto report=bem::run_backtest(recordings,symbol,config);
        for(std::size_t r=0;r<report.recordings.size();++r){
            const auto& rec=report.recordings[r];const auto& p=rec.summary;
            std::cout<<"recording["<<r<<"] path="<<rec.path<<" format=BEM"<<p.format_version<<" run_id="<<p.run_id
                     <<" events="<<rec.events<<" synced_generations="<<p.synced_generations<<" reconnects="<<p.reconnects
                     <<" depth_resyncs="<<p.depth_resyncs<<" bbo_mismatches="<<rec.bbo_mismatches
                     <<" flow_overflows="<<rec.flow_overflows
                     <<" truncated_tail="<<p.truncated_tail<<" exposure_unknown="<<rec.exposure_unknown
                     <<" comparable="<<rec.clean()
                     <<" ending_position_steps="<<rec.ending_position_steps[0]<<','
                     <<rec.ending_position_steps[1]<<','<<rec.ending_position_steps[2]<<','
                     <<rec.ending_position_steps[3]<<" late_fills_by_model="
                     <<rec.late_fills_by_model[0]<<','<<rec.late_fills_by_model[1]<<','
                     <<rec.late_fills_by_model[2]<<','<<rec.late_fills_by_model[3]<<"\n";
            bem_app::print_engine_config(p);
        }
        const auto& grid=report.recordings.front().grid;
        std::cout<<"strategy=touch side="<<(s.buy&&s.sell?"both":s.buy?"buy":"sell")<<" qty="<<config.qty
                 <<" max_position="<<(config.max_position.empty()?config.qty:config.max_position)
                 <<" gate="<<bem::gate_name(s.gate)<<" gate_entry="<<s.gate_entry<<" gate_exit="<<s.gate_exit
                 <<" ofi_window_ms="<<bem::kFlowWindowsNs[s.ofi_window]/1'000'000
                 <<" requote_ticks="<<s.requote_ticks<<" min_age_ms="<<s.min_order_age_ns/1'000'000
                 <<" ttl_ms="<<s.order_ttl_ns/1'000'000
                 <<" max_new_orders_per_minute_per_side="<<s.max_new_orders_per_minute_per_side
                 <<" hold_ms="<<s.max_hold_ns/1'000'000<<" stop_ticks="<<s.stop_ticks
                 <<" ack_ms="<<config.ack_latency_ns/1'000'000
                 <<" cancel_ms="<<config.cancel_latency_ns/1'000'000<<" fee_bps="<<config.fee_bps
                 <<" taker_fee_bps="<<config.taker_fee_bps
                 <<" tick="<<bem::format_atoms(grid.tick_atoms)<<"\n";
        // ticks x steps -> quote currency
        const double quote=static_cast<double>(grid.tick_atoms)*static_cast<double>(grid.step_atoms)/1e16;
        std::cout<<"comparable_recordings=";
        std::size_t comparable=0;
        std::array<std::size_t,4> model_counts{};
        std::array<double,4> model_minutes{};
        for(const auto& rec:report.recordings)if(rec.clean()){
            ++comparable;
            const auto minutes=static_cast<double>(rec.last_event_ns-rec.first_event_ns)/60e9;
            for(std::size_t m=0;m<model_counts.size();++m)if(rec.model_comparable[m]){
                ++model_counts[m];model_minutes[m]+=minutes;
            }
        }
        std::cout<<comparable<<'/'<<report.recordings.size()<<" (unclean recordings excluded from signal study;"
                 <<" late-fill affected models excluded separately)\n";
        for(std::size_t model_index=0;model_index<report.models.size();++model_index){
            const auto& m=report.models[model_index];
            if(model_counts[model_index]==0){
                std::cout<<"model="<<m.model<<" comparable_recordings=0/"<<report.recordings.size()
                         <<" pnl=unavailable\n";
                continue;
            }
            std::cout<<"model="<<m.model<<" orders="<<m.orders<<" filled_orders="<<m.filled_orders
                     <<" canceled="<<m.canceled<<" rejected="<<m.rejected
                     <<" comparable_recordings="<<model_counts[model_index]
                     <<" orders_per_min=";
            value(model_minutes[model_index]>0?static_cast<double>(m.orders)/model_minutes[model_index]:
                  std::numeric_limits<double>::quiet_NaN());
            std::cout<<" cancel_to_fill=";
            value(m.all.total_fills()>0?static_cast<double>(m.canceled)/static_cast<double>(m.all.total_fills()):
                  std::numeric_limits<double>::quiet_NaN());
            for(std::size_t t=0;t<m.all.fills.size();++t)
                std::cout<<' '<<type_name(t)<<"_fills="<<m.all.fills[t]<<' '<<type_name(t)<<"_qty_steps="<<m.all.qty[t];
            std::cout<<"\n";
            markouts("all",m.all,-1);
            for(std::size_t t=0;t<m.all.fills.size();++t)if(m.all.fills[t])markouts(type_name(t),m.all,static_cast<int>(t));
            for(const auto& [session,stats]:m.sessions){
                markouts(std::string("session=")+std::string(session)+" fills="+std::to_string(stats.total_fills()),stats,-1);
                std::cout<<"  session="<<session<<" marked_1s_edge_quote=";
                value(stats.marked_edge_ticks(2)*quote);
                std::cout<<" (fills with a full 1s horizon, after supplied fill fees)\n";
            }
            std::cout<<"  pnl gross_quote=";value(m.pnl_ticks*quote);
            std::cout<<" fees_quote=";value(m.all.fee_ticks*quote);
            std::cout<<" net_quote=";value((m.pnl_ticks-m.all.fee_ticks)*quote);
            std::cout<<" (fills marked at each recording's last mid)\n";
            std::cout<<"  realized_quote=";value(m.realized_pnl_ticks*quote);
            std::cout<<" unrealized_quote=";value(m.unrealized_pnl_ticks*quote);
            std::cout<<" open_exposure_recordings="<<m.open_exposure_recordings;
            std::cout<<" terminal_liquidation_cost_quote=";value(m.liquidation_cost_ticks*quote);
            std::cout<<" estimated_liquidation_net_quote=";
            value((m.pnl_ticks-m.all.fee_ticks-m.liquidation_cost_ticks-m.terminal_taker_fee_ticks)*quote);
            std::cout<<" (best quote and supplied taker fee; no future slippage)\n";
            std::cout<<"  cancel_requests";
            if(m.cancel_requests.empty())std::cout<<" -";
            for(const auto& [reason,count]:m.cancel_requests)std::cout<<' '<<reason<<'='<<count;
            std::cout<<"\n";
            for(const auto& [reason,count]:m.submit_refusals)std::cout<<"  submit_refused count="<<count<<" reason="<<reason<<"\n";
        }
        const auto& study=report.study;
        if(study.grid_ns>0){
            std::cout<<"signal_study samples="<<study.samples<<" grid_ms="<<study.grid_ns/1'000'000
                     <<" (READY only, receive timeline; dmid = later mid - mid, ticks)\n";
            for(std::size_t k=0;k<bem::kStudySignals.size();++k){
                const auto& row=study.stats[k];
                std::cout<<"  signal="<<bem::kStudySignals[k]<<" n_neg="<<row[0].bucket_n[0]<<" n_zero="<<row[0].bucket_n[1]
                         <<" n_pos="<<row[0].bucket_n[2]<<" ic";
                for(std::size_t h=0;h<row.size();++h){std::cout<<' '<<bem::kMarkoutNames[h]<<'=';value(row[h].ic());}
                std::cout<<" dmid_pos_minus_neg";
                for(std::size_t h=0;h<row.size();++h){
                    std::cout<<' '<<bem::kMarkoutNames[h]<<'=';value(row[h].bucket_mean(2)-row[h].bucket_mean(0));
                }
                std::cout<<"\n";
            }
        }
        if(!csv.empty()){
            bem::write_backtest_csv(report,csv);
            std::cout<<"csv="<<csv<<"_orders.csv,"<<csv<<"_fills.csv\n";
        }
        return report.exit_code();
    }catch(const std::exception& e){std::cerr<<"backtest failed: "<<e.what()<<"\n";return 2;}
}
