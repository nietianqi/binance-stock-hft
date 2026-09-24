#include "bem/async_recorder.hpp"
#include "bem/engine.hpp"
#include "bem/json.hpp"
#include "bem/latency.hpp"
#include "bem/net.hpp"
#include "bem/spsc.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>

#ifndef BEM_VERSION
#define BEM_VERSION "dev"
#endif

namespace {
using namespace std::chrono;
constexpr std::string_view kRestHost="fapi.binance.com";
constexpr std::string_view kStreamHost="fstream.binance.com";
constexpr int kSnapshotLimit=1000;
constexpr auto kSnapshotRetry=milliseconds(500);
constexpr std::uint64_t kMaxSnapshotHttpFailures=5;
constexpr auto kBootstrapTimeout=seconds(30);
constexpr auto kMaxWait=milliseconds(200);
constexpr auto kReportEvery=seconds(5);
constexpr int kMaxRunSeconds=7*24*60*60;
constexpr int kDefaultRotateSeconds=23*60*60;

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> g_interrupted{false};
void on_interrupt(int){g_interrupted.store(true,std::memory_order_relaxed);}

std::int64_t mono_now(){return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();}
std::int64_t utc_now(){return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();}
std::string lowercase(std::string s){for(char& c:s)if(c>='A'&&c<='Z')c=static_cast<char>(c+('a'-'A'));return s;}
void check_symbol(const std::string& s){
    if(s.empty()||s.size()>24)throw std::invalid_argument("invalid symbol");
    for(char c:s)if((c<'A'||c>'Z')&&(c<'0'||c>'9'))throw std::invalid_argument("invalid symbol");
}
int parse_seconds(std::string_view text,int maximum,std::string_view label){
    int value=0;const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),value);
    if(error!=std::errc{} || end!=text.data()+text.size() || value<1 || value>maximum)
        throw std::invalid_argument(std::string(label)+" must be an integer from 1 to "+std::to_string(maximum));
    return value;
}
int parse_rotation(std::string_view text){
    constexpr std::string_view prefix="--rotate-seconds=";
    if(!text.starts_with(prefix))throw std::invalid_argument("unknown capture option");
    return parse_seconds(text.substr(prefix.size()),kDefaultRotateSeconds,"rotate-seconds");
}
bem::RecordKind classify(std::string_view frame){
    auto stream=bem::json_member(frame,"stream");
    if(!stream.empty()){
        auto name=bem::json_string(stream);
        if(name.find("@depth")!=std::string_view::npos)return bem::RecordKind::DepthDelta;
        if(name.find("@bookTicker")!=std::string_view::npos)return bem::RecordKind::BookTicker;
        if(name.find("@aggTrade")!=std::string_view::npos)return bem::RecordKind::AggTrade;
        if(name.find("@markPrice")!=std::string_view::npos)return bem::RecordKind::MarkPrice;
    }
    auto inner=bem::json_member(frame,"data");if(inner.empty())inner=frame;
    auto event=bem::json_string(bem::json_member(inner,"e"));
    if(event=="depthUpdate")return bem::RecordKind::DepthDelta;
    if(event=="bookTicker")return bem::RecordKind::BookTicker;
    if(event=="aggTrade")return bem::RecordKind::AggTrade;
    if(event=="markPriceUpdate")return bem::RecordKind::MarkPrice;
    throw std::runtime_error("unsupported Binance market event");
}

struct RawFrame {
    bem::RecordKind kind{};
    std::uint64_t ingress_seq{};
    std::int64_t mono{},utc{};
    std::string payload;
};
using FrameQueue=bem::SpscRing<RawFrame,2048>;

// Producer-to-core wakeup. The generation only changes under the mutex, so a signal
// between the core's check and its wait cannot be lost.
class Wake {
public:
    void signal(){{std::lock_guard lock(mutex_);++generation_;}cv_.notify_one();}
    std::uint64_t generation(){std::lock_guard lock(mutex_);return generation_;}
    void wait(std::uint64_t seen,steady_clock::time_point until){
        std::unique_lock lock(mutex_);
        cv_.wait_until(lock,until,[&]{return generation_!=seen;});
    }
private:
    std::mutex mutex_;std::condition_variable cv_;std::uint64_t generation_{0};
};
// The ingress sequence and both receive clocks are taken under one lock, so the merged
// order of the two reader threads never runs backwards in monotonic time.
class IngressClock {
public:
    struct Stamp {std::uint64_t seq;std::int64_t mono,utc;};
    Stamp stamp(){std::lock_guard lock(mutex_);return {next_++,mono_now(),utc_now()};}
    std::uint64_t issued(){std::lock_guard lock(mutex_);return next_-1;}
private:
    std::mutex mutex_;std::uint64_t next_{1};
};
class Failure {
public:
    void set(std::string what){std::lock_guard lock(mutex_);if(!failed_){error_=std::move(what);failed_=true;}}
    [[nodiscard]] bool failed() const noexcept {return failed_.load();}
    std::string error(){std::lock_guard lock(mutex_);return error_;}
private:
    std::mutex mutex_;std::string error_;std::atomic<bool> failed_{false};
};
// REST depth snapshots on their own thread. The thread is the last member, so it is
// joined before the state it writes is destroyed.
class SnapshotFetcher {
public:
    struct Result {bool ok{false};std::uint64_t generation{0};std::string body;};
    SnapshotFetcher(std::string path,Wake& wake):path_(std::move(path)),wake_(wake){}
    [[nodiscard]] bool running() const noexcept {return worker_.joinable();}
    void start(std::uint64_t generation){
        if(worker_.joinable())throw std::logic_error("snapshot fetch already running");
        worker_=std::jthread([this,generation]{
            Result result;result.generation=generation;
            try{result.body=bem::https_get(kRestHost,path_);result.ok=true;}
            catch(const std::exception& e){result.body=e.what();}
            {std::lock_guard lock(mutex_);result_=std::move(result);}
            done_.store(true,std::memory_order_release);
            wake_.signal();
        });
    }
    // The finished result, once; nothing while idle or in flight.
    std::optional<Result> take(){
        if(!done_.load(std::memory_order_acquire))return std::nullopt;
        worker_.join();done_.store(false);
        std::lock_guard lock(mutex_);
        return std::move(result_);
    }
private:
    std::string path_;
    Wake& wake_;
    std::mutex mutex_;
    Result result_;
    std::atomic<bool> done_{false};
    std::jthread worker_;
};
struct Reader {
    std::string name,path;
    std::unique_ptr<FrameQueue> queue=std::make_unique<FrameQueue>();
    bem::WebSocketStats stats;
    std::atomic<bool> done{false};
    std::string error; // core reads only after done.load(acquire)
    std::jthread thread; // last: joined before the members it uses are destroyed
};
class FatalReaderError : public std::runtime_error {
public:using std::runtime_error::runtime_error;
};
void start_reader(Reader& reader,Wake& wake,IngressClock& clock,Failure& failure){
    if(reader.thread.joinable())throw std::logic_error("reader already running");
    reader.error.clear();reader.done.store(false,std::memory_order_relaxed);
    reader.thread=std::jthread([&reader,&wake,&clock,&failure](std::stop_token stop){
        try{
            bem::websocket_read(kStreamHost,reader.path,stop,[&](std::string_view payload){
                const auto stamp=clock.stamp();
                bem::RecordKind kind{};
                try{kind=classify(payload);}
                catch(const std::exception& e){throw FatalReaderError(e.what());}
                RawFrame frame{kind,stamp.seq,stamp.mono,stamp.utc,std::string(payload)};
                if(!reader.queue->try_push(std::move(frame)))throw FatalReaderError("market queue overflow");
                wake.signal();
            },bem::WebSocketOptions{},&reader.stats);
            if(!stop.stop_requested())reader.error="stream ended unexpectedly";
        }catch(const FatalReaderError& e){
            reader.error=e.what();failure.set(reader.name+" stream: "+reader.error);
        }catch(const std::exception& e){
            reader.error=e.what();
        }
        reader.done.store(true,std::memory_order_release);
        wake.signal();
    });
}
struct StreamGap {std::int64_t last{0},max_ns{0};std::uint64_t count{0};};
std::string run_info(const std::string& symbol,const Reader& pub,const Reader& market,
                     const std::string& snapshot_path,int seconds,int rotate_seconds){
    std::random_device random;
    const auto run_id=std::to_string(utc_now())+"-"+std::to_string(random());
    return R"({"format":"BEM3","version":")" BEM_VERSION R"(","run_id":")"+run_id+
           R"(","symbol":")"+symbol+R"(","stream_host":")"+std::string(kStreamHost)+
           R"(","public":")"+pub.path+R"(","market":")"+market.path+
           R"(","snapshot":")"+snapshot_path+R"(","seconds":)"+std::to_string(seconds)+
           R"(,"rotate_seconds":)"+std::to_string(rotate_seconds)+"}";
}
void report(std::string_view name,const bem::LatencyHistogram& h){
    std::cout<<name<<"_us_upper p50="<<h.quantile_upper_us(500)
             <<" p99="<<h.quantile_upper_us(990)
             <<" p99.9="<<h.quantile_upper_us(999)
             <<" max="<<(h.max_ns()+999)/1000<<" samples="<<h.count()<<"\n";
}
}

int main(int argc,char** argv){
    if(argc<4 || argc>5){std::cerr<<"usage: bem_capture SYMBOL output.bem SECONDS [--rotate-seconds=82800]\n"
                        "Read-only: no API key, account access or order capability. Ctrl+C stops early.\n";return 64;}
    try{
        const std::string symbol=argv[1];check_symbol(symbol);
        const int run_seconds=parse_seconds(argv[3],kMaxRunSeconds,"seconds");
        const int rotate_seconds=argc==5?parse_rotation(argv[4]):kDefaultRotateSeconds;
        std::signal(SIGINT,on_interrupt);
        std::signal(SIGTERM,on_interrupt);
#ifdef SIGBREAK
        std::signal(SIGBREAK,on_interrupt); // Ctrl+Break on Windows consoles
#endif
        const auto lower=lowercase(symbol);
        const std::string snapshot_path="/fapi/v1/depth?symbol="+symbol+"&limit="+std::to_string(kSnapshotLimit);
        const auto exchange=bem::https_get(kRestHost,"/fapi/v1/exchangeInfo");
        auto engine=std::make_unique<bem::MarketEngine>(bem::parse_instrument_rules(exchange,symbol));
        const auto& grid=engine->grid();
        auto recorder=std::make_unique<bem::AsyncRecorder>(argv[2]);

        Wake wake;IngressClock clock;Failure failure;
        Reader pub{"public","/public/stream?streams="+lower+"@depth@100ms/"+lower+"@bookTicker"};
        Reader market{"market","/market/stream?streams="+lower+"@aggTrade/"+lower+"@markPrice@1s"};
        recorder->append(bem::RecordKind::RunInfo,
            run_info(symbol,pub,market,snapshot_path,run_seconds,rotate_seconds),mono_now(),utc_now());
        recorder->append(bem::RecordKind::ExchangeInfo,exchange,mono_now(),utc_now());
        start_reader(pub,wake,clock,failure);start_reader(market,wake,clock,failure);

        bem::LatencyHistogram queue_delay,record_cost,core_cost,snapshot_cost;
        std::array<StreamGap,9> gaps{};
        std::uint64_t frames=0,depth_frames=0,generation_depth_frames=0,next_seq=1;
        std::uint64_t depth_resyncs=0;
        bool rebuild_requested=false;
        std::string last_depth_error;
        std::int64_t last_frame_ns=0;
        std::optional<RawFrame> pending_public,pending_market;
        auto pop_next=[&]()->std::optional<RawFrame>{
            if(!pending_public){RawFrame f;if(pub.queue->try_pop(f))pending_public=std::move(f);}
            if(!pending_market){RawFrame f;if(market.queue->try_pop(f))pending_market=std::move(f);}
            for(auto* slot:{&pending_public,&pending_market})
                if(*slot && (*slot)->ingress_seq==next_seq){
                    RawFrame f=std::move(**slot);slot->reset();++next_seq;return f;
                }
            return std::nullopt;
        };
        auto process=[&](const RawFrame& f){
            if(rebuild_requested)return; // keep recording old frames until the generation boundary
            switch(f.kind){
            case bem::RecordKind::DepthDelta:
                ++depth_frames;++generation_depth_frames;
                if(!engine->on_depth(bem::parse_depth_delta(f.payload,symbol,grid,f.mono))){
                    rebuild_requested=true;++depth_resyncs;
                    last_depth_error=engine->book().error();
                }
                break;
            case bem::RecordKind::BookTicker:engine->on_ticker(bem::parse_book_ticker(f.payload,symbol,grid,f.mono));break;
            case bem::RecordKind::AggTrade:(void)engine->on_trade(bem::parse_agg_trade(f.payload,symbol,grid,f.mono));break;
            case bem::RecordKind::MarkPrice:engine->on_mark_price(bem::parse_mark_price(f.payload,symbol,f.mono));break;
            default:throw std::logic_error("unexpected stream frame kind");
            }
        };
        auto consume=[&](RawFrame& f){
            const auto start=mono_now();
            queue_delay.observe(start-f.mono);
            auto& gap=gaps[static_cast<std::size_t>(f.kind)];
            if(gap.last>0)gap.max_ns=std::max(gap.max_ns,f.mono-gap.last);
            gap.last=f.mono;++gap.count;last_frame_ns=f.mono;
            std::exception_ptr failed_frame;
            try{process(f);}catch(...){failed_frame=std::current_exception();}
            const auto processed=mono_now();
            core_cost.observe(processed-start);
            // Recorded after parsing so the payload moves instead of being copied; a frame
            // that failed is still recorded before its error propagates.
            recorder->append(f.kind,std::move(f.payload),f.mono,f.utc,f.ingress_seq);
            record_cost.observe(mono_now()-processed);
            ++frames;
            if(failed_frame)std::rethrow_exception(failed_frame);
        };
        auto drain_through=[&](std::uint64_t watermark){
            const auto limit=steady_clock::now()+seconds(3);
            while(next_seq<=watermark){
                if(failure.failed())throw std::runtime_error(failure.error());
                if(auto f=pop_next()){consume(*f);continue;}
                if(steady_clock::now()>=limit)throw std::runtime_error("ingress sequence stalled");
                wake.wait(wake.generation(),steady_clock::now()+milliseconds(2));
            }
        };

        SnapshotFetcher fetcher(snapshot_path,wake);
        auto next_snapshot_at=steady_clock::now();
        std::optional<steady_clock::time_point> bootstrap_deadline;
        std::uint64_t snapshot_requests=0,snapshot_http_failures=0,consecutive_snapshot_failures=0;
        std::array<std::uint64_t,4> bridge_results{};
        auto handle_snapshot=[&](const SnapshotFetcher::Result& result){
            if(rebuild_requested || result.generation!=engine->generation() ||
               pub.done.load(std::memory_order_acquire) ||
               market.done.load(std::memory_order_acquire))return;
            if(!result.ok){
                ++snapshot_http_failures;
                if(++consecutive_snapshot_failures>kMaxSnapshotHttpFailures)
                    throw std::runtime_error("snapshot HTTP failed: "+result.body);
                next_snapshot_at=steady_clock::now()+kSnapshotRetry*(1<<std::min<std::uint64_t>(consecutive_snapshot_failures,4));
                return;
            }
            consecutive_snapshot_failures=0;
            // Every frame accepted before the response reaches the book first. Timestamp
            // the actual offer to the core, which may be delayed by queue draining.
            drain_through(clock.issued());
            if(rebuild_requested)return;
            const auto offered_mono=mono_now(),offered_utc=utc_now();
            recorder->append(bem::RecordKind::DepthSnapshot,result.body,offered_mono,offered_utc);
            const auto started=mono_now();
            const auto status=engine->on_snapshot(bem::parse_depth_snapshot(result.body,grid),offered_mono);
            snapshot_cost.observe(mono_now()-started);
            ++bridge_results[static_cast<std::size_t>(status)];
            if(status==bem::BridgeStatus::Failed)
                throw std::runtime_error("snapshot bridge failed: "+engine->book().error());
            if(status==bem::BridgeStatus::SnapshotTooOld)next_snapshot_at=steady_clock::now()+kSnapshotRetry;
        };

        // Progress goes to stdout from its own thread, never from the core.
        std::atomic<std::uint64_t> frames_seen{0};
        std::atomic<int> run_state{static_cast<int>(bem::RunState::Bootstrap)};
        std::jthread reporter([&](std::stop_token stop){
            auto next=steady_clock::now()+kReportEvery;
            while(!stop.stop_requested()){
                std::this_thread::sleep_for(milliseconds(100));
                if(steady_clock::now()<next)continue;
                next+=kReportEvery;
                std::cout<<"frames="<<frames_seen.load()<<" state="
                         <<bem::run_state_name(static_cast<bem::RunState>(run_state.load()))<<std::endl;
            }
        });

        const auto deadline=steady_clock::now()+seconds(run_seconds);
        auto epoch_started=steady_clock::now();
        auto reconnect_delay=milliseconds(250);
        std::uint64_t reconnects=0;
        auto stop_readers=[&]{
            pub.thread.request_stop();market.thread.request_stop();
            while(!pub.done.load(std::memory_order_acquire) ||
                  !market.done.load(std::memory_order_acquire)){
                const auto seen=wake.generation();
                bool progressed=false;
                while(auto f=pop_next()){consume(*f);progressed=true;}
                if(!progressed)wake.wait(seen,steady_clock::now()+kMaxWait);
            }
            if(pub.thread.joinable())pub.thread.join();
            if(market.thread.joinable())market.thread.join();
            while(auto f=pop_next())consume(*f);
            if(failure.failed())throw std::runtime_error(failure.error());
            if(next_seq!=clock.issued()+1)throw std::runtime_error("ingress sequence stalled during reconnect");
        };
        auto rotate=[&](std::string_view reason,bool delayed){
            stop_readers();
            const auto next_generation=engine->generation()+1;
            recorder->append(bem::RecordKind::Control,
                bem::reconnect_control_payload(next_generation,reason),mono_now(),utc_now());
            engine->reconnect();++reconnects;
            rebuild_requested=false;
            generation_depth_frames=0;bootstrap_deadline.reset();
            consecutive_snapshot_failures=0;next_snapshot_at=steady_clock::now();
            run_state.store(static_cast<int>(bem::RunState::Bootstrap),std::memory_order_relaxed);
            if(delayed){
                const auto until=std::min(deadline,steady_clock::now()+reconnect_delay);
                reconnect_delay=std::min(reconnect_delay*2,milliseconds(30'000));
                while(!g_interrupted.load() && !recorder->failed() && steady_clock::now()<until){
                    const auto seen=wake.generation();
                    wake.wait(seen,std::min(until,steady_clock::now()+kMaxWait));
                }
            }
            if(!g_interrupted.load() && !recorder->failed() && steady_clock::now()<deadline){
                start_reader(pub,wake,clock,failure);start_reader(market,wake,clock,failure);
                epoch_started=steady_clock::now();
            }
        };
        auto next_state_update=steady_clock::now();
        while(!failure.failed() && !recorder->failed() && !g_interrupted.load() && steady_clock::now()<deadline){
            const auto seen=wake.generation();
            bool progressed=false;
            // Bound each batch so snapshot completion, stop requests and health checks
            // are serviced even while the exchange keeps the queues nonempty.
            for(std::size_t batch=0;batch<256;++batch){
                auto f=pop_next();
                if(!f)break;
                consume(*f);progressed=true;
                if(rebuild_requested)break;
            }
            if(auto result=fetcher.take()){handle_snapshot(*result);progressed=true;}
            const auto now=steady_clock::now();
            const auto& book=engine->book();
            const bool public_ended=pub.done.load(std::memory_order_acquire);
            const bool market_ended=market.done.load(std::memory_order_acquire);
            const bool bbo_fault=engine->bbo_faulted();
            const bool scheduled=now-epoch_started>=seconds(rotate_seconds);
            if(public_ended || market_ended || rebuild_requested || bbo_fault || scheduled){
                const auto reason=rebuild_requested?"depth_invalid":public_ended?"public_stream":
                    market_ended?"market_stream":bbo_fault?"bbo_mismatch":"scheduled";
                if(public_ended && !pub.error.empty())std::cerr<<"reconnecting public stream: "<<pub.error<<"\n";
                if(market_ended && !market.error.empty())std::cerr<<"reconnecting market stream: "<<market.error<<"\n";
                if(rebuild_requested)std::cerr<<"rebuilding invalid depth book: "<<last_depth_error<<"\n";
                rotate(reason,std::string_view(reason)!="scheduled");
                continue;
            }
            if(book.state()==bem::DataState::Synced){
                bootstrap_deadline.reset();reconnect_delay=milliseconds(250);
            }else if(generation_depth_frames>0){
                if(!bootstrap_deadline)bootstrap_deadline=now+kBootstrapTimeout;
                if(now>*bootstrap_deadline)throw std::runtime_error("local book did not synchronize within 30s");
                if(book.awaiting_snapshot() && !fetcher.running() && now>=next_snapshot_at){
                    fetcher.start(engine->generation());++snapshot_requests;next_snapshot_at=now+kSnapshotRetry;
                }
            }
            frames_seen.store(frames,std::memory_order_relaxed);
            if(now>=next_state_update){
                run_state.store(static_cast<int>(engine->health(mono_now()).state),std::memory_order_relaxed);
                next_state_update=now+milliseconds(100);
            }
            if(!progressed)wake.wait(seen,std::min(deadline,now+kMaxWait));
        }
        const bool interrupted=g_interrupted.load();
        stop_readers();
        reporter.request_stop();reporter.join();
        recorder->close();

        const auto& book=engine->book();
        const bool synced=book.state()==bem::DataState::Synced;
        std::cout<<"captured frames="<<frames<<" depth="<<depth_frames<<" book="<<(synced?"SYNCED":"NOT_SYNCED")
                 <<" signal_at_last_frame="<<engine->health(last_frame_ns).reason
                 <<" update_id="<<book.last_update_id()<<" reconnects="<<reconnects
                 <<" interrupted="<<interrupted<<"\n";
        std::cout<<"snapshot requests="<<snapshot_requests<<" http_failures="<<snapshot_http_failures
                 <<" synced="<<bridge_results[0]<<" awaiting_events="<<bridge_results[1]
                 <<" too_old="<<bridge_results[2]<<" stale_events_dropped="<<book.stale_events_dropped()
                 <<" pruned_levels="<<book.pruned_levels()<<"\n";
        std::cout<<"bbo_checks="<<engine->bbo_checks()<<" bbo_mismatches="<<engine->bbo_mismatches()<<"\n";
        std::cout<<"depth_resyncs="<<depth_resyncs<<"\n";
        const std::array<std::pair<const char*,bem::RecordKind>,4> streams{{
            {"depth",bem::RecordKind::DepthDelta},{"bookTicker",bem::RecordKind::BookTicker},
            {"aggTrade",bem::RecordKind::AggTrade},{"markPrice",bem::RecordKind::MarkPrice}}};
        std::cout<<"stream_max_gap_ms";
        for(const auto& [name,kind]:streams){
            const auto& gap=gaps[static_cast<std::size_t>(kind)];
            std::cout<<" "<<name<<"="<<gap.max_ns/1'000'000<<"("<<gap.count<<")";
        }
        std::cout<<"\n";
        for(const Reader* reader:{&pub,&market}){
            const auto& s=reader->stats;
            std::cout<<"heartbeat "<<reader->name<<" sent="<<s.heartbeats_sent<<" replies="<<s.heartbeat_replies
                     <<" errors="<<s.heartbeat_errors<<" rtt_us_upper p50="<<s.heartbeat_rtt.quantile_upper_us(500)
                     <<" max="<<(s.heartbeat_rtt.max_ns()+999)/1000<<"\n";
        }
        report("queue",queue_delay);report("record_enqueue",record_cost);
        report("core",core_cost);report("snapshot_seed",snapshot_cost);
        if(!synced){std::cerr<<"capture failed: local book never synchronized\n";return 2;}
        if(engine->bbo_mismatches()>0){std::cerr<<"capture failed: BBO mismatch at matching update ID\n";return 2;}
        if(depth_resyncs>0){std::cerr<<"capture failed: depth sequence required rebuilding\n";return 2;}
        return 0;
    }catch(const std::exception& e){std::cerr<<"capture failed: "<<e.what()<<"\n";return 2;}
}
