#include "bem/capture.hpp"
#include "bem/net.hpp"
#include "report_util.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#ifndef BEM_VERSION
#define BEM_VERSION "dev"
#endif

namespace {
constexpr std::int64_t kMaxRunSeconds=7*24*60*60;
// Binance closes stream connections after 24 hours; rotate before that.
constexpr std::int64_t kMaxRotateSeconds=23*60*60;

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> g_interrupted{false};
void on_interrupt(int){g_interrupted.store(true,std::memory_order_relaxed);}

void check_symbol(const std::string& s){
    if(s.empty()||s.size()>24)throw std::invalid_argument("invalid symbol");
    for(char c:s)if((c<'A'||c>'Z')&&(c<'0'||c>'9'))throw std::invalid_argument("invalid symbol");
}
void apply_option(bem::CaptureConfig& config,std::string_view arg){
    const auto eq=arg.find('=');
    if(!arg.starts_with("--") || eq==std::string_view::npos)throw std::invalid_argument("invalid option "+std::string(arg));
    const auto name=arg.substr(2,eq-2),value=arg.substr(eq+1);
    if(name=="rotate-seconds")
        config.rotate_every=std::chrono::seconds(bem_app::parse_int(value,1,kMaxRotateSeconds,"rotate-seconds"));
    else if(name=="min-free-mb")
        config.min_free_bytes=static_cast<std::uint64_t>(bem_app::parse_int(value,0,1LL<<30,"min-free-mb"))*1024*1024;
    else if(name=="clock-sync-seconds")
        config.clock_sync_every=std::chrono::seconds(bem_app::parse_int(value,1,3600,"clock-sync-seconds"));
    else throw std::invalid_argument("unknown option "+std::string(arg));
}
bem::CaptureTransport live_transport(){
    return {
        [](std::string_view host,std::string_view path){return bem::https_get(host,path);},
        [](std::string_view host,std::string_view path,std::stop_token stop,
           const std::function<void(std::string_view)>& on_message,
           const bem::WebSocketOptions& options,bem::WebSocketStats* stats){
            bem::websocket_read(host,path,stop,on_message,options,stats);
        },
        [](const std::string& recording){
            const auto directory=std::filesystem::absolute(recording).parent_path();
            return static_cast<std::uint64_t>(std::filesystem::space(directory).available);
        }};
}
}

int main(int argc,char** argv){
    if(argc<4){std::cerr<<"usage: bem_capture SYMBOL output.bem SECONDS [--rotate-seconds=82800]"
                         " [--min-free-mb=1024] [--clock-sync-seconds=60]\n"
                         "Read-only: no API key, account access or order capability. Ctrl+C stops early.\n";return 64;}
    try{
        bem::CaptureConfig config;
        config.symbol=argv[1];check_symbol(config.symbol);
        config.output_path=argv[2];
        config.duration=std::chrono::seconds(bem_app::parse_int(argv[3],1,kMaxRunSeconds,"seconds"));
        config.version=BEM_VERSION;
        for(int i=4;i<argc;++i)apply_option(config,argv[i]);
        std::signal(SIGINT,on_interrupt);
        std::signal(SIGTERM,on_interrupt);
#ifdef SIGBREAK
        std::signal(SIGBREAK,on_interrupt); // Ctrl+Break on Windows consoles
#endif
        const auto transport=live_transport();
        // Progress arrives on the session's monitor thread, never on the core.
        const auto r=bem::run_capture(config,transport,g_interrupted,[](const bem::CaptureProgress& p){
            std::cout<<"frames="<<p.frames<<" state="<<bem::run_state_name(p.state)<<" reconnects="<<p.reconnects
                     <<" free_mb="<<p.free_bytes/(1024*1024)<<std::endl;
        });
        std::cout<<"captured frames="<<r.frames<<" depth="<<r.depth_frames<<" book="<<(r.synced?"SYNCED":"NOT_SYNCED")
                 <<" signal_at_last_frame="<<r.signal_at_last_frame<<" update_id="<<r.update_id
                 <<" reconnects="<<r.reconnects<<" stop="<<bem::capture_stop_name(r.stop)<<"\n";
        if(r.reconnects){
            std::cout<<"reconnect_reasons";
            for(std::size_t i=0;i<bem::kReconnectReasons.size();++i)
                if(r.reconnects_by_reason[i])std::cout<<" "<<bem::kReconnectReasons[i]<<"="<<r.reconnects_by_reason[i];
            std::cout<<"\n";
        }
        std::cout<<"snapshot requests="<<r.snapshot_requests<<" http_failures="<<r.snapshot_http_failures
                 <<" synced="<<r.bridge_results[0]<<" awaiting_events="<<r.bridge_results[1]
                 <<" too_old="<<r.bridge_results[2]<<" stale_events_dropped="<<r.stale_events_dropped
                 <<" pruned_levels="<<r.pruned_levels<<"\n";
        std::cout<<"bbo_checks="<<r.bbo_checks<<" bbo_mismatches="<<r.bbo_mismatches
                 <<" depth_resyncs="<<r.depth_resyncs<<" synced_generations="<<r.synced_generations
                 <<" heartbeat_records="<<r.heartbeats<<" free_mb="<<r.free_bytes/(1024*1024)<<"\n";
        bem_app::print_clock(r.clock);
        if(r.clock_failures)std::cout<<"clock_failures="<<r.clock_failures<<"\n";
        bem_app::print_streams(r.streams);
        for(const auto& [name,ws]:{std::pair{"public",&r.public_ws},std::pair{"market",&r.market_ws}}){
            std::cout<<"heartbeat "<<name<<" sent="<<ws->heartbeats_sent<<" replies="<<ws->heartbeat_replies
                     <<" errors="<<ws->heartbeat_errors<<" rtt_us_upper p50="<<ws->heartbeat_rtt.quantile_upper_us(500)
                     <<" max="<<(ws->heartbeat_rtt.max_ns()+999)/1000<<"\n";
        }
        bem_app::print_histogram("queue",r.queue_delay);bem_app::print_histogram("record_enqueue",r.record_cost);
        bem_app::print_histogram("core",r.core_cost);bem_app::print_histogram("snapshot_seed",r.snapshot_cost);
        // Exit 0: clean. Exit 3: the recording is usable but needs review. Exit 2: no
        // generation ever synchronized, or an unrecoverable error.
        const auto code=r.exit_code();
        const char* prefix=code==2?"capture failed: ":"capture completed with caveats: ";
        if(r.stop==bem::CaptureStop::DiskLow)std::cerr<<prefix<<"free disk space fell below the watermark\n";
        if(!r.synced)std::cerr<<prefix<<"local book not synchronized at the end\n";
        if(r.bbo_mismatches>0)std::cerr<<prefix<<"BBO mismatch at matching update ID\n";
        if(r.depth_resyncs>0)std::cerr<<prefix<<"depth sequence required rebuilding\n";
        return code;
    }catch(const std::exception& e){std::cerr<<"capture failed: "<<e.what()<<"\n";return 2;}
}
