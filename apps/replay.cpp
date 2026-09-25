#include "bem/replay.hpp"
#include "report_util.hpp"
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc,char** argv){
    if(argc<3){
        std::cerr<<"usage: bem_replay SYMBOL recording.bem [--liveness-ms=N] [--depth-lag-ms=N] [--stabilize-ms=N]\n"
                   "Exit 0 clean, 3 usable with caveats, 2 unusable or failed.\n";
        return 64;
    }
    try{
        bem_app::EngineOverrides overrides;
        for(int i=3;i<argc;++i)
            if(!overrides.parse(argv[i]))throw std::invalid_argument("unknown option "+std::string(argv[i]));
        const auto r=bem::replay_recording(argv[2],argv[1],overrides.adjust());
        if(r.truncated_tail)std::cerr<<"warning: recording ends with a truncated record; replayed the complete prefix\n";
        std::cout<<"format=BEM"<<r.format_version<<" run_id="<<r.run_id<<" frames="<<r.frames
                 <<" depth="<<r.depth<<" trades="<<r.trades<<" update_id="<<r.health.depth_update_id
                 <<" book="<<(r.synced?"SYNCED":"INVALID")<<" reconnects="<<r.reconnects
                 <<" signal_at_last_frame="<<r.health.reason<<" truncated_tail="<<r.truncated_tail<<"\n";
        bem_app::print_engine_config(r);
        std::cout<<"snapshots="<<r.snapshots<<" synced="<<r.bridges[0]<<" awaiting_events="<<r.bridges[1]
                 <<" too_old="<<r.bridges[2]<<" stale_events_dropped="<<r.stale_events_dropped
                 <<" pruned_levels="<<r.pruned_levels
                 <<" bbo_checks="<<r.bbo_checks<<" bbo_mismatches="<<r.bbo_mismatches<<"\n";
        std::cout<<"depth_resyncs="<<r.depth_resyncs<<" skipped_invalid_frames="<<r.skipped_invalid_frames
                 <<" synced_generations="<<r.synced_generations<<" heartbeat_records="<<r.heartbeats<<"\n";
        bem_app::print_clock(r.clock);
        bem_app::print_streams(r.streams);
        const auto& f=r.health.features;
        if(f.valid)
            std::cout<<"spread_ticks="<<f.spread_ticks<<" spread_bps="<<f.spread_bps
                     <<" microprice_ticks="<<f.microprice_ticks<<" top_from_ticker="<<f.top_from_ticker
                     <<" obi_top5="<<(f.obi_valid[2]?std::to_string(f.obi[2]):"invalid")<<"\n";
        return r.exit_code();
    }catch(const std::exception& e){std::cerr<<"replay failed: "<<e.what()<<"\n";return 2;}
}
