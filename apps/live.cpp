#include "bem/binance_rest.hpp"
#include "bem/capture.hpp"
#include "bem/json.hpp"
#include "bem/live_risk.hpp"
#include "bem/live_ledger.hpp"
#include "bem/live_trader.hpp"
#include "bem/rules.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <algorithm>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {
std::atomic<bool> interrupted{false};
void on_signal(int){interrupted=true;}
std::string file_text(const std::string& path){
    std::ifstream file(path,std::ios::binary);
    if(!file)throw std::runtime_error("configuration unavailable");
    const std::string body(std::istreambuf_iterator<char>{file},{});
    if(body.size()>65536)throw std::runtime_error("configuration too large");
    return body;
}
std::int64_t quote_steps(const bem::Grid& grid,std::int64_t price,std::int64_t target_usdt){
    const auto target=static_cast<long double>(target_usdt)*bem::kAtomScale*bem::kAtomScale/
                      (static_cast<long double>(price)*grid.step_atoms);
    if(target<1||target>100'000'000)throw std::runtime_error("target clip outside exchange grid");
    auto steps=static_cast<std::int64_t>(target);
    while(steps>1&&bem::compare_products(price,grid.qty_atoms(steps),
                                         100*bem::kAtomScale,bem::kAtomScale)>0)--steps;
    while(bem::compare_products(price,grid.qty_atoms(steps),
                                50*bem::kAtomScale,bem::kAtomScale)<0)++steps;
    if(bem::compare_products(price,grid.qty_atoms(steps),
                             100*bem::kAtomScale,bem::kAtomScale)>0)
        throw std::runtime_error("50-100 USDT clip unavailable on exchange grid");
    return steps;
}
bem::CaptureTransport transport(){
    return {
        [](std::string_view host,std::string_view path){return bem::https_get(host,path);},
        [](std::string_view host,std::string_view path,std::stop_token stop,
           const std::function<void(std::string_view)>& callback,
           const bem::WebSocketOptions& options,bem::WebSocketStats* stats){
            bem::websocket_read(host,path,stop,callback,options,stats);
        },
        [](const std::string& path){
            return static_cast<std::uint64_t>(std::filesystem::space(
                std::filesystem::absolute(path).parent_path()).available);
        }};
}
}
int main(int argc,char** argv){
    if(argc!=3||std::string_view(argv[1])!="--confirm-orders"){
        std::cerr<<"usage: bem_live --confirm-orders SECONDS\n"
                    "Live Binance USD-M strategy. Uses production.risk.json and local credentials.\n";
        return 64;
    }
    try{
        const auto seconds=std::stoi(argv[2]);
        if(seconds<1||seconds>86400)throw std::invalid_argument("duration out of range");
        const auto limits=bem::parse_live_risk_limits(file_text("configs/production.risk.json"));
        if(!limits.enabled||limits.symbols.empty())throw std::runtime_error("live orders disabled by risk configuration");
        auto credentials=bem::load_binance_credentials("configs/secrets.production.local.json");
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(seconds);
        std::signal(SIGINT,on_signal);std::signal(SIGTERM,on_signal);
#ifdef SIGBREAK
        std::signal(SIGBREAK,on_signal);
#endif
        std::filesystem::create_directories("state/recordings");
        struct Session {
            std::string symbol;
            std::unique_ptr<bem::LiveTrader> trader;
            bem::CaptureConfig capture_config;
            std::thread capture;
            std::atomic<bool> capture_done{false};
            std::string capture_error;
        };
        std::vector<std::unique_ptr<Session>> sessions;
        std::atomic<bool> capture_stop{false};
        auto stop_sessions=[&]{
            capture_stop=true;
            for(auto& session:sessions)if(session->trader)session->trader->shutdown();
            for(auto& session:sessions)if(session->capture.joinable())session->capture.join();
        };
        bool faulted=false;
        std::string fault_reason,capture_error;
        try{
            auto ledger=std::make_shared<bem::LiveLedger>("state/production.live.json",limits);
            auto income_cache=std::make_shared<bem::LiveIncomeCache>();
            auto order_budget=std::make_shared<bem::LiveOrderBudget>();
            for(const auto& symbol:limits.symbols){
                auto session=std::make_unique<Session>();
                session->symbol=symbol;
                const auto info=bem::https_get("fapi.binance.com","/fapi/v1/exchangeInfo?symbol="+symbol);
                const auto rules=bem::parse_instrument_rules(info,symbol);
                const auto grid=bem::parse_exchange_grid(info,symbol);
                if(!rules.limit_order||!rules.post_only_gtx)
                    throw std::runtime_error("exchange does not support required order types for "+symbol);
                const auto ticker=bem::https_get("fapi.binance.com","/fapi/v1/ticker/bookTicker?symbol="+symbol);
                const auto bid=bem::parse_atoms(bem::json_string(bem::json_member(ticker,"bidPrice")));
                const auto ask=bem::parse_atoms(bem::json_string(bem::json_member(ticker,"askPrice")));
                if(bid<=0||ask<=bid)throw std::runtime_error("invalid market spread for "+symbol);
                bem::TouchQuoterConfig quoter;
                quoter.qty_steps=quote_steps(grid,(bid+ask)/2,75);
                quoter.max_abs_position_steps=quote_steps(grid,(bid+ask)/2,100)*5;
                quoter.gate=bem::TouchQuoterConfig::Gate::None;
                quoter.min_net_exit_bps=2;
                quoter.live_managed_opening_orders=true;
                quoter.max_new_orders_per_minute_per_side=6;
                session->trader=std::make_unique<bem::LiveTrader>(
                    bem::BinanceRest(credentials),limits,symbol,grid,quoter,
                    "state/production.live.json",bem::websocket_read,ledger,true,
                    income_cache,order_budget);
                sessions.push_back(std::move(session));
                sessions.back()->trader->start();
                std::cout<<"active_symbol="<<symbol<<std::endl;
            }
            for(auto& session:sessions){
                auto& config=session->capture_config;
                config.symbol=session->symbol;
                config.output_path="state/recordings/live_"+session->symbol+"_"+
                    std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count())+".bem";
                config.duration=std::max(std::chrono::milliseconds(1),
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()));
                config.min_free_bytes=1ull<<30;
                auto* current=session.get();
                config.on_market=[current](const bem::MarketEngine& market,std::int64_t ns){
                    current->trader->on_market(market,ns);
                };
                session->capture=std::thread([current,&capture_stop]{
                    try{
                        const auto report=bem::run_capture(current->capture_config,transport(),capture_stop);
                        if(report.stop==bem::CaptureStop::DiskLow)
                            current->capture_error="recording disk space low";
                    }catch(const std::exception& e){current->capture_error=e.what();}
                    current->capture_done=true;
                });
            }
            while(!interrupted&&std::chrono::steady_clock::now()<deadline){
                if(std::filesystem::exists("state/live.stop"))break;
                for(auto& session:sessions){
                    if(session->capture_done){
                        capture_error=session->symbol+": "+session->capture_error;
                        break;
                    }
                    session->trader->pump();
                    if(session->trader->faulted()){
                        faulted=true;
                        fault_reason=session->symbol+": "+session->trader->fault_reason();
                        break;
                    }
                }
                if(faulted||!capture_error.empty())break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }catch(...){stop_sessions();throw;}
        stop_sessions();
        std::uint64_t total_orders=0;
        for(const auto& session:sessions){
            total_orders+=session->trader->orders_sent();
            if(session->trader->faulted()&&!faulted){
                faulted=true;fault_reason=session->symbol+": "+session->trader->fault_reason();
            }
        }
        std::cout<<"live_orders_sent="<<total_orders
                 <<" state="<<(faulted?"STOPPED_RISK":"STOPPED")<<'\n';
        if(faulted)std::cerr<<"live stopped: "<<fault_reason<<'\n';
        if(!capture_error.empty())std::cerr<<"capture stopped: "<<capture_error<<'\n';
        return faulted||!capture_error.empty()?2:0;
    }catch(const std::exception& e){std::cerr<<"live startup failed: "<<e.what()<<'\n';return 2;}
}
