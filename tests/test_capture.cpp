// Capture session against a scripted exchange: every recovery path runs in milliseconds
// with no network, and each recording is replayed through the same code as bem_replay.
#include "bem/capture.hpp"
#include "bem/replay.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono;
using namespace std::chrono_literals;
int assertions=0;
void check(bool condition,const char* message){++assertions;if(!condition)throw std::runtime_error(message);}
template<class F> void fails_with(F&& f,const char* text){
    std::string what;try{f();}catch(const std::exception& e){what=e.what();}
    if(what.find(text)==std::string::npos)std::cerr<<"unexpected error: \""<<what<<"\"\n";
    check(what.find(text)!=std::string::npos,text);
}
constexpr auto kExchange=R"({"symbols":[{"symbol":"NVDAUSDT","status":"TRADING","contractType":"TRADIFI_PERPETUAL",
"orderTypes":["LIMIT"],"timeInForce":["GTC","GTX"],"filters":[
{"filterType":"PRICE_FILTER","minPrice":"0.01","maxPrice":"20000","tickSize":"0.01"},
{"filterType":"LOT_SIZE","stepSize":"0.01","minQty":"0.01","maxQty":"30000"},
{"filterType":"MIN_NOTIONAL","notional":"5"}]}]})";
std::int64_t utc_ms(){return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();}
std::string qty(std::int64_t steps){
    const auto cents=steps%100;
    return std::to_string(steps/100)+(cents<10?".0":".")+std::to_string(cents);
}

// One order book shared by the diff stream and the REST snapshot, a server clock with
// a fixed offset, and scripted faults. Faults apply to the first connection only, so a
// reconnect recovers.
class FakeExchange {
public:
    std::int64_t clock_offset_ms{0};
    int disconnect_public_after{-1};
    int gap_at{-1};
    int bbo_mismatch_at{-1};
    int garbage_at{-1};
    int failing_snapshots{0};
    bool snapshots_always_fail{false};
    bool clock_fails{false};
    std::atomic<std::uint64_t> free_bytes{1ull<<40};

    std::string get(std::string_view path){
        if(path=="/fapi/v1/exchangeInfo")return kExchange;
        std::lock_guard lock(mutex_);
        if(path=="/fapi/v1/time"){
            if(clock_fails)throw std::runtime_error("HTTPS status 503");
            return R"({"serverTime":)"+std::to_string(server_ms())+"}";
        }
        if(path.starts_with("/fapi/v1/depth?symbol=NVDAUSDT")){
            ++snapshot_calls_;
            if(snapshots_always_fail || snapshot_calls_<=failing_snapshots)throw std::runtime_error("HTTPS status 503");
            return R"({"lastUpdateId":)"+std::to_string(update_id_)+R"(,"bids":[["180.00",")"+qty(bid_)+
                   R"("]],"asks":[["180.02",")"+qty(ask_)+R"("]]})";
        }
        throw std::runtime_error("unexpected REST path");
    }
    void stream(std::string_view path,std::stop_token stop,const std::function<void(std::string_view)>& on_message){
        const bool is_public=path.starts_with("/public/");
        int connection=0;
        {std::lock_guard lock(mutex_);connection=is_public?++public_connections_:++market_connections_;}
        for(int i=0;!stop.stop_requested();++i){
            std::vector<std::string> out;
            {
                std::lock_guard lock(mutex_);
                const bool first=connection==1;
                if(is_public){
                    if(first && i==disconnect_public_after)throw std::runtime_error("simulated disconnect");
                    if(first && i==garbage_at)out.push_back(R"({"result":null,"id":7})");
                    out.push_back(depth(first && i==gap_at));
                    out.push_back(ticker(first && i==bbo_mismatch_at));
                }else{
                    out.push_back(mark());
                    if(i%3==0)out.push_back(trade());
                }
            }
            for(const auto& message:out)on_message(message);
            std::this_thread::sleep_for(milliseconds(is_public?2:10));
        }
    }
    int public_connections(){std::lock_guard lock(mutex_);return public_connections_;}
    int market_connections(){std::lock_guard lock(mutex_);return market_connections_;}
private:
    std::int64_t server_ms() const {return utc_ms()+clock_offset_ms;}
    std::string depth(bool break_pu){
        const auto previous=update_id_;++update_id_;
        bid_=450+static_cast<std::int64_t>(update_id_%97);
        const auto e=std::to_string(server_ms()),id=std::to_string(update_id_);
        return R"({"stream":"nvdausdt@depth@100ms","data":{"e":"depthUpdate","E":)"+e+R"(,"T":)"+e+
               R"(,"s":"NVDAUSDT","U":)"+id+R"(,"u":)"+id+R"(,"pu":)"+std::to_string(break_pu?previous-1:previous)+
               R"(,"b":[["180.00",")"+qty(bid_)+R"("]],"a":[]}})";
    }
    std::string ticker(bool wrong){
        const auto e=std::to_string(server_ms());
        return R"({"stream":"nvdausdt@bookTicker","data":{"e":"bookTicker","u":)"+std::to_string(update_id_)+
               R"(,"E":)"+e+R"(,"T":)"+e+R"(,"s":"NVDAUSDT","b":"180.00","B":")"+qty(bid_+(wrong?1:0))+
               R"(","a":"180.02","A":")"+qty(ask_)+R"("}})";
    }
    std::string mark(){
        const auto now=server_ms();
        return R"({"stream":"nvdausdt@markPrice@1s","data":{"e":"markPriceUpdate","E":)"+std::to_string(now)+
               R"(,"s":"NVDAUSDT","p":"180.01000000","i":"180.01000000","r":"0.00010000","T":)"+
               std::to_string(now+3'600'000)+"}}";
    }
    std::string trade(){
        const auto e=std::to_string(server_ms());
        return R"({"stream":"nvdausdt@aggTrade","data":{"e":"aggTrade","E":)"+e+R"(,"a":)"+std::to_string(trade_id_++)+
               R"(,"s":"NVDAUSDT","p":"180.01","q":"0.10","nq":"0.10","T":)"+e+R"(,"m":false}})";
    }
    std::mutex mutex_;
    std::uint64_t update_id_{1000},trade_id_{1};
    std::int64_t bid_{500},ask_{400};
    int public_connections_{0},market_connections_{0},snapshot_calls_{0};
};

bem::CaptureTransport transport(FakeExchange& x){
    return {
        [&x](std::string_view,std::string_view path){return x.get(path);},
        [&x](std::string_view,std::string_view path,std::stop_token stop,
             const std::function<void(std::string_view)>& on_message,const bem::WebSocketOptions&,bem::WebSocketStats*){
            x.stream(path,stop,on_message);
        },
        [&x](const std::string&){return x.free_bytes.load();}};
}
bem::CaptureConfig config(const std::string& path,milliseconds duration){
    bem::CaptureConfig c;
    c.symbol="NVDAUSDT";c.output_path=path;c.duration=duration;
    c.snapshot_retry=20ms;c.reconnect_initial=10ms;c.reconnect_max=40ms;c.bootstrap_timeout=3s;
    c.disk_check_every=10ms;c.clock_sync_every=150ms;c.progress_every=1h;c.min_free_bytes=1ull<<20;
    return c;
}
std::string temp(const char* name){
    const auto path=(std::filesystem::temp_directory_path()/(std::string("bem_capture_test_")+name+".bem")).string();
    std::filesystem::remove(path);
    return path;
}

void test_clean_capture(){
    FakeExchange x;x.clock_offset_ms=5000;
    const auto path=temp("clean");std::atomic<bool> stop{false};
    const auto r=bem::run_capture(config(path,600ms),transport(x),stop);
    check(r.clean() && r.reconnects==0 && r.stop==bem::CaptureStop::Duration,"clean capture");
    check(r.snapshot_requests==1 && r.bbo_checks>0 && r.bbo_mismatches==0,"one snapshot and consistent BBO");
    check(r.clock.samples>=2 && std::llabs(r.clock.offset_ns-5'000'000'000LL)<20'000'000,"clock offset estimated");
    check(r.streams[0].count>20 && r.streams[0].aged>0 && r.streams[0].age.quantile_upper_us(990)<50'000,
          "depth age corrected by the server clock");
    check(r.streams[3].count>10 && r.streams[2].count>3,"market stream recorded");
    const auto replay=bem::replay_recording(path,"NVDAUSDT");
    check(replay.clean() && replay.reconnects==0 && replay.depth==r.depth_frames &&
          replay.clock_syncs==r.clock.samples && replay.streams[0].aged>0,"replay matches capture");
    std::filesystem::remove(path);
}
void test_stream_disconnect(){
    FakeExchange x;x.disconnect_public_after=15;
    const auto path=temp("disconnect");std::atomic<bool> stop{false};
    const auto r=bem::run_capture(config(path,900ms),transport(x),stop);
    check(r.reconnects>=1 && r.clean() && r.snapshot_requests>=2,"disconnect rebuilt from a new snapshot");
    check(x.public_connections()>=2 && x.market_connections()>=2,"both connections replaced");
    const auto replay=bem::replay_recording(path,"NVDAUSDT");
    check(replay.clean() && replay.reconnects==r.reconnects,"replay crosses the generation boundary");
    std::filesystem::remove(path);
}
void test_depth_gap(){
    FakeExchange x;x.gap_at=15;
    const auto path=temp("gap");std::atomic<bool> stop{false};
    const auto r=bem::run_capture(config(path,900ms),transport(x),stop);
    check(r.depth_resyncs==1 && r.reconnects>=1 && r.synced && !r.clean(),"gap rebuilt and flagged");
    const auto replay=bem::replay_recording(path,"NVDAUSDT");
    check(replay.depth_resyncs==1 && replay.synced && !replay.clean(),"replay reports the invalid interval");
    std::filesystem::remove(path);
}
void test_snapshot_retries(){
    FakeExchange x;x.failing_snapshots=2;
    const auto path=temp("snapshot_retry");std::atomic<bool> stop{false};
    const auto r=bem::run_capture(config(path,600ms),transport(x),stop);
    check(r.snapshot_http_failures==2 && r.clean(),"snapshot failures retried");
    std::filesystem::remove(path);

    // A REST outage keeps the capture alive: backoff, then rebuild on bootstrap timeout.
    FakeExchange y;y.snapshots_always_fail=true;
    auto c=config(temp("snapshot_outage"),900ms);c.bootstrap_timeout=200ms;
    const auto outage=bem::run_capture(c,transport(y),stop);
    const auto timeouts=outage.reconnects_by_reason[5];
    check(bem::kReconnectReasons[5]=="bootstrap_timeout" && timeouts>=2 && outage.reconnects==timeouts,
          "bootstrap timeout rebuilds connections");
    check(!outage.synced && !outage.clean() && outage.snapshot_http_failures>=4,"outage reported, not fatal");
    const auto replay=bem::replay_recording(c.output_path,"NVDAUSDT");
    check(replay.reconnects==outage.reconnects && !replay.clean(),"replay sees the unsynced outage");
    std::filesystem::remove(c.output_path);
}
void test_bbo_mismatch(){
    FakeExchange x;x.bbo_mismatch_at=15;
    const auto path=temp("bbo");std::atomic<bool> stop{false};
    const auto r=bem::run_capture(config(path,900ms),transport(x),stop);
    check(r.bbo_mismatches==1 && r.reconnects>=1 && r.synced && !r.clean(),"BBO mismatch forces a rebuild");
    const auto replay=bem::replay_recording(path,"NVDAUSDT");
    check(replay.bbo_mismatches==1 && replay.reconnects==r.reconnects,"replay reproduces the mismatch");
    std::filesystem::remove(path);
}
void test_scheduled_rotation(){
    FakeExchange x;
    const auto path=temp("rotation");std::atomic<bool> stop{false};
    auto c=config(path,600ms);c.rotate_every=150ms;
    const auto r=bem::run_capture(c,transport(x),stop);
    check(r.reconnects>=2 && r.depth_resyncs==0 && r.bbo_mismatches==0,"scheduled rotations");
    const auto replay=bem::replay_recording(path,"NVDAUSDT");
    check(replay.reconnects==r.reconnects && replay.depth_resyncs==0,"replay follows every rotation");
    std::filesystem::remove(path);
}
void test_interrupt(){
    FakeExchange x;
    const auto path=temp("interrupt");std::atomic<bool> stop{false};
    std::jthread interrupter([&]{std::this_thread::sleep_for(150ms);stop=true;});
    const auto started=steady_clock::now();
    const auto r=bem::run_capture(config(path,10s),transport(x),stop);
    check(r.stop==bem::CaptureStop::Interrupted && steady_clock::now()-started<3s,"interrupt stops promptly");
    check(!bem::replay_recording(path,"NVDAUSDT").truncated_tail,"interrupted recording is complete");
    std::filesystem::remove(path);
}
void test_disk_watermark(){
    std::atomic<bool> stop{false};
    FakeExchange x;x.free_bytes=1024;
    const auto refused=temp("disk_refused");
    fails_with([&]{(void)bem::run_capture(config(refused,1s),transport(x),stop);},"watermark");
    check(!std::filesystem::exists(refused),"no recording without space");

    FakeExchange y;
    const auto path=temp("disk_low");
    std::jthread filler([&]{std::this_thread::sleep_for(150ms);y.free_bytes=1024;});
    const auto r=bem::run_capture(config(path,5s),transport(y),stop);
    check(r.stop==bem::CaptureStop::DiskLow && !r.clean() && r.free_bytes==1024,"low space stops the capture");
    check(!bem::replay_recording(path,"NVDAUSDT").truncated_tail,"stopped recording is complete");
    std::filesystem::remove(path);
}
void test_clock_unavailable(){
    FakeExchange x;x.clock_fails=true;
    const auto path=temp("no_clock");std::atomic<bool> stop{false};
    const auto r=bem::run_capture(config(path,400ms),transport(x),stop);
    check(r.clean() && r.clock.samples==0 && r.clock_failures>=1 && r.streams[0].aged==0,
          "capture continues without message ages");
    std::filesystem::remove(path);
}
void test_unparsable_frame(){
    FakeExchange x;x.garbage_at=10;
    const auto path=temp("garbage");std::atomic<bool> stop{false};
    fails_with([&]{(void)bem::run_capture(config(path,2s),transport(x),stop);},"public stream");
    std::filesystem::remove(path);
}
}
int main(){
    try{
        test_clean_capture();test_stream_disconnect();test_depth_gap();test_snapshot_retries();
        test_bbo_mismatch();test_scheduled_rotation();test_interrupt();test_disk_watermark();
        test_clock_unavailable();test_unparsable_frame();
        std::cout<<"PASS "<<assertions<<" assertions\n";return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<"\n";return 1;}
}
