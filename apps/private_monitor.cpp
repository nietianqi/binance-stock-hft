#include "bem/binance_rest.hpp"
#include "bem/binance_state.hpp"
#include "bem/json.hpp"
#include "bem/live_risk.hpp"
#include "bem/net.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>

namespace {
std::atomic<bool> interrupted{false};
void signal_handler(int){interrupted=true;}
std::string body_or_throw(const bem::HttpResponse& r){
    if(r.status!=200)throw std::runtime_error("Binance account preflight HTTP "+std::to_string(r.status));
    return r.body;
}
}
int main(int argc,char** argv){
    if(argc!=2){std::cerr<<"usage: bem_private_monitor SECONDS\nRead-only private stream and account reconciliation check.\n";return 64;}
    try{
        const auto seconds=std::stoi(argv[1]);
        if(seconds<1||seconds>3600)throw std::invalid_argument("duration out of range");
        std::ifstream risk_file("configs/production.risk.json",std::ios::binary);
        if(!risk_file)throw std::runtime_error("risk configuration unavailable");
        const std::string risk_text(std::istreambuf_iterator<char>{risk_file},{});
        const auto risk=bem::parse_live_risk_limits(risk_text);
        bem::BinanceRest rest(bem::load_binance_credentials("configs/secrets.production.local.json"));
        rest.sync_time();
        const auto listen=body_or_throw(rest.create_listen_key());
        const auto key=std::string(bem::json_string(bem::json_member(listen,"listenKey")));
        if(key.size()<32||key.size()>128||key.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789")!=std::string::npos)
            throw std::runtime_error("invalid private listen key");
        std::atomic<bool> connected{false},disconnected{false};
        std::atomic<std::uint64_t> order_events{0},account_events{0},other_events{0};
        std::signal(SIGINT,signal_handler);
        std::signal(SIGTERM,signal_handler);
        bem::WebSocketOptions options;
        options.heartbeat_interval=std::chrono::milliseconds(0);
        options.on_connected=[&]{connected=true;};
        std::jthread stream([&](std::stop_token stop){
            try{
                bem::websocket_read("fstream.binance.com","/private/ws/"+key,stop,
                    [&](std::string_view payload){
                        const auto event=bem::parse_private_event(payload);
                        if(event.kind==bem::PrivateEventKind::Order)++order_events;
                        else if(event.kind==bem::PrivateEventKind::Account)++account_events;
                        else if(event.kind==bem::PrivateEventKind::ListenKeyExpired)disconnected=true;
                        else ++other_events;
                    },options);
            }catch(...){if(!stop.stop_requested())disconnected=true;}
        });
        const auto connect_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while(!connected&&!disconnected&&std::chrono::steady_clock::now()<connect_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if(!connected||disconnected)throw std::runtime_error("private stream connection failed");
        const auto account=body_or_throw(rest.account());
        const auto mode=body_or_throw(rest.position_mode());
        const auto positions=body_or_throw(rest.positions());
        const auto orders=body_or_throw(rest.open_orders());
        const auto state=bem::parse_binance_account(account,mode,positions,orders);
        const auto now_ms=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto day_start=(now_ms/86'400'000)*86'400'000;
        const auto income=bem::json_array_elements(body_or_throw(rest.income(day_start,now_ms)),1000);
        bool config_ok=true,fees_ok=true;
        for(const auto& symbol:risk.symbols){
            const auto config=body_or_throw(rest.symbol_config(symbol));
            const auto fee=body_or_throw(rest.commission_rate(symbol));
            const auto settings=bem::json_array_elements(config,2);
            if(settings.size()!=1)throw std::runtime_error("symbol configuration ambiguous");
            const auto margin=bem::json_string(bem::json_member(settings[0],"marginType"));
            const auto leverage=bem::json_i64(bem::json_member(settings[0],"leverage"));
            config_ok=config_ok&&margin=="ISOLATED"&&leverage>0&&leverage<=risk.max_leverage;
            fees_ok=fees_ok&&!bem::json_member(fee,"makerCommissionRate").empty()&&
                    !bem::json_member(fee,"takerCommissionRate").empty();
        }
        std::cout<<"private_stream=CONNECTED can_trade="<<state.can_trade
                 <<" one_way="<<state.one_way<<" single_asset="<<state.single_asset
                 <<" isolated_config="<<config_ok<<" fees_known="<<fees_ok
                 <<" positions="<<state.positions.size()<<" open_orders="<<state.open_orders<<'\n';
        std::cout<<"daily_income_rows_first_page="<<income.size()<<'\n';
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(seconds);
        auto next_keepalive=std::chrono::steady_clock::now()+std::chrono::minutes(30);
        while(!interrupted&&!disconnected&&std::chrono::steady_clock::now()<deadline){
            if(std::chrono::steady_clock::now()>=next_keepalive){
                (void)body_or_throw(rest.keepalive_listen_key());
                next_keepalive=std::chrono::steady_clock::now()+std::chrono::minutes(30);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        stream.request_stop();
        if(stream.joinable())stream.join();
        std::cout<<"private_stream="<<(disconnected?"DISCONNECTED":"STOPPED")
                 <<" order_events="<<order_events<<" account_events="<<account_events
                 <<" other_events="<<other_events<<'\n';
        return disconnected?2:0;
    }catch(const std::exception& e){
        std::cerr<<"private monitor failed: "<<e.what()<<'\n';return 2;
    }
}
