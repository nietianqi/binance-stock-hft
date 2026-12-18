#include "bem/capture.hpp"
#include "bem/async_recorder.hpp"
#include "bem/json.hpp"
#include "bem/spsc.hpp"
#include <algorithm>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>

namespace bem {
namespace {
using namespace std::chrono;
constexpr std::string_view kRestHost="fapi.binance.com";
constexpr std::string_view kStreamHost="fstream.binance.com";
constexpr int kSnapshotLimit=1000;
constexpr int kClockSamples=3; // keep the shortest round trip
constexpr auto kMaxWait=milliseconds(200);

std::int64_t mono_now(){return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();}
std::int64_t utc_now(){return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();}
std::string lowercase(std::string s){for(char& c:s)if(c>='A'&&c<='Z')c=static_cast<char>(c+('a'-'A'));return s;}
std::string megabytes(std::uint64_t bytes){return std::to_string(bytes/(1024*1024));}
RecordKind classify(std::string_view frame){
    auto stream=json_member(frame,"stream");
    if(!stream.empty()){
        auto name=json_string(stream);
        if(name.find("@depth")!=std::string_view::npos)return RecordKind::DepthDelta;
        if(name.find("@bookTicker")!=std::string_view::npos)return RecordKind::BookTicker;
        if(name.find("@aggTrade")!=std::string_view::npos)return RecordKind::AggTrade;
        if(name.find("@markPrice")!=std::string_view::npos)return RecordKind::MarkPrice;
    }
    auto inner=json_member(frame,"data");if(inner.empty())inner=frame;
    auto event=json_string(json_member(inner,"e"));
    if(event=="depthUpdate")return RecordKind::DepthDelta;
    if(event=="bookTicker")return RecordKind::BookTicker;
    if(event=="aggTrade")return RecordKind::AggTrade;
    if(event=="markPriceUpdate")return RecordKind::MarkPrice;
    throw std::runtime_error("unsupported Binance market event");
}

struct RawFrame {
    RecordKind kind{};
    std::uint64_t ingress_seq{};
    std::int64_t mono{},utc{};
    std::string payload;
};
using FrameQueue=SpscRing<RawFrame,2048>;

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
// One REST job at a time on its own thread. The thread is the last member, so it is
// joined before the state it writes is destroyed. Jobs report errors in Result.
template<class Result> class AsyncJob {
public:
    explicit AsyncJob(Wake& wake):wake_(wake){}
    [[nodiscard]] bool running() const noexcept {return worker_.joinable();}
    template<class Job> void start(Job job){
        if(worker_.joinable())throw std::logic_error("REST job already running");
        worker_=std::jthread([this,job=std::move(job)]{
            Result result=job();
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
    Wake& wake_;
    std::mutex mutex_;
    Result result_{};
    std::atomic<bool> done_{false};
    std::jthread worker_;
};
struct SnapshotResult {bool ok{false};std::uint64_t generation{0};std::string body;};
struct ClockResult {bool ok{false};ClockSample sample;std::string error;};
struct Reader {
    std::string name,path;
    std::unique_ptr<FrameQueue> queue=std::make_unique<FrameQueue>();
    WebSocketStats stats;
    std::atomic<bool> done{true};
    std::string error; // the core reads it only after done.load(acquire)
    std::jthread thread; // last: joined before the members it uses are destroyed
};
class FatalReaderError : public std::runtime_error {
public:using std::runtime_error::runtime_error;
};

class Session {
public:
    Session(const CaptureConfig& config,const CaptureTransport& transport,
            const std::atomic<bool>& interrupted,const std::function<void(const CaptureProgress&)>& progress)
        :config_(config),transport_(transport),interrupted_(interrupted),progress_(progress),
         lower_(lowercase(config.symbol)),
         snapshot_path_("/fapi/v1/depth?symbol="+config.symbol+"&limit="+std::to_string(kSnapshotLimit)),
         reconnect_delay_(config.reconnect_initial),
         pub_{"public","/public/stream?streams="+lower_+"@depth@100ms/"+lower_+"@bookTicker"},
         market_{"market","/market/stream?streams="+lower_+"@aggTrade/"+lower_+"@markPrice@1s"} {
        if(config_.symbol.empty() || config_.output_path.empty() || config_.duration<=milliseconds::zero() ||
           config_.rotate_every<=milliseconds::zero() || config_.clock_sync_every<=milliseconds::zero() ||
           config_.disk_check_every<=milliseconds::zero() || config_.progress_every<=milliseconds::zero() ||
           config_.snapshot_retry<=milliseconds::zero() || config_.reconnect_initial<=milliseconds::zero() ||
           config_.reconnect_max<config_.reconnect_initial || config_.bootstrap_timeout<=milliseconds::zero() ||
           !transport_.https_get || !transport_.websocket_read || !transport_.free_bytes)
            throw std::invalid_argument("invalid capture configuration");
    }
    CaptureReport run();
private:
    void start_reader(Reader& reader);
    std::optional<RawFrame> pop_next();
    void process(const RawFrame& f);
    void consume(RawFrame& f);
    void drain_through(std::uint64_t watermark);
    void request_snapshot();
    void handle_snapshot(const SnapshotResult& result);
    ClockResult sample_clock() const;
    void handle_clock(const ClockResult& result);
    void stop_readers();
    void rotate(std::string_view reason,bool delayed);
    void monitor(std::stop_token stop);
    std::string run_info() const;

    const CaptureConfig& config_;
    const CaptureTransport& transport_;
    const std::atomic<bool>& interrupted_;
    const std::function<void(const CaptureProgress&)>& progress_;
    std::string lower_,snapshot_path_;
    CaptureReport report_;
    std::unique_ptr<MarketEngine> engine_;
    std::unique_ptr<AsyncRecorder> recorder_;
    Wake wake_;
    IngressClock clock_;
    Failure failure_;
    std::uint64_t next_seq_{1},generation_depth_frames_{0},consecutive_snapshot_failures_{0},clock_samples_{0};
    bool rebuild_requested_{false},generation_synced_{false};
    std::string last_depth_error_;
    std::int64_t last_frame_ns_{0};
    std::optional<RawFrame> pending_public_,pending_market_;
    steady_clock::time_point deadline_{},epoch_started_{},next_snapshot_at_{},next_clock_at_{};
    std::optional<steady_clock::time_point> bootstrap_deadline_;
    milliseconds reconnect_delay_;
    ClockEstimate clock_estimate_;
    // Shared with the monitor thread.
    std::atomic<std::uint64_t> frames_seen_{0},reconnects_seen_{0},free_bytes_{0};
    std::atomic<int> run_state_{static_cast<int>(RunState::Bootstrap)};
    std::atomic<bool> disk_low_{false};
    // Threads last: each is joined before the members above are destroyed.
    Reader pub_,market_;
    AsyncJob<SnapshotResult> snapshots_{wake_};
    AsyncJob<ClockResult> clock_job_{wake_};
    std::jthread monitor_;
};

void Session::start_reader(Reader& reader){
    if(reader.thread.joinable())throw std::logic_error("reader already running");
    reader.error.clear();reader.done.store(false,std::memory_order_relaxed);
    reader.thread=std::jthread([this,&reader](std::stop_token stop){
        const auto enqueue=[&](RecordKind kind,std::string payload,const IngressClock::Stamp& stamp){
            RawFrame frame{kind,stamp.seq,stamp.mono,stamp.utc,std::move(payload)};
            if(!reader.queue->try_push(std::move(frame)))throw FatalReaderError("market queue overflow");
            wake_.signal();
        };
        try{
            // Answered heartbeats travel in stream order with the market data, so replay
            // knows the connection was alive while the book was quiet.
            auto options=config_.websocket;
            options.on_heartbeat=[&](std::int64_t rtt_ns){
                enqueue(RecordKind::Heartbeat,heartbeat_payload(reader.name,rtt_ns),clock_.stamp());
            };
            transport_.websocket_read(kStreamHost,reader.path,stop,[&](std::string_view payload){
                const auto stamp=clock_.stamp();
                RecordKind kind{};
                try{kind=classify(payload);}
                catch(const std::exception& e){throw FatalReaderError(e.what());}
                enqueue(kind,std::string(payload),stamp);
            },options,&reader.stats);
            if(!stop.stop_requested())reader.error="stream ended unexpectedly";
        }catch(const FatalReaderError& e){
            reader.error=e.what();failure_.set(reader.name+" stream: "+reader.error);
        }catch(const std::exception& e){
            reader.error=e.what();
        }
        reader.done.store(true,std::memory_order_release);
        wake_.signal();
    });
}
std::optional<RawFrame> Session::pop_next(){
    if(!pending_public_){RawFrame f;if(pub_.queue->try_pop(f))pending_public_=std::move(f);}
    if(!pending_market_){RawFrame f;if(market_.queue->try_pop(f))pending_market_=std::move(f);}
    for(auto* slot:{&pending_public_,&pending_market_})
        if(*slot && (*slot)->ingress_seq==next_seq_){
            RawFrame f=std::move(**slot);slot->reset();++next_seq_;return f;
        }
    return std::nullopt;
}
void Session::process(const RawFrame& f){
    if(rebuild_requested_)return; // keep recording old frames until the generation boundary
    const auto& symbol=config_.symbol;
    const auto& grid=engine_->grid();
    std::int64_t event_ms=0;
    switch(f.kind){
    case RecordKind::DepthDelta:{
        ++report_.depth_frames;++generation_depth_frames_;
        auto d=parse_depth_delta(f.payload,symbol,grid,f.mono);
        align_event_time(d,f.utc,clock_estimate_);
        event_ms=d.exchange_time_ms;
        if(!engine_->on_depth(d)){
            rebuild_requested_=true;++report_.depth_resyncs;
            last_depth_error_=engine_->book().error();
        }
        break;
    }
    case RecordKind::BookTicker:{
        auto t=parse_book_ticker(f.payload,symbol,grid,f.mono);
        align_event_time(t,f.utc,clock_estimate_);
        event_ms=t.exchange_time_ms;engine_->on_ticker(t);break;
    }
    case RecordKind::AggTrade:{
        auto t=parse_agg_trade(f.payload,symbol,grid,f.mono);
        align_event_time(t,f.utc,clock_estimate_);
        event_ms=t.event_time_ms;(void)engine_->on_trade(t);break;
    }
    case RecordKind::MarkPrice:{
        const auto m=parse_mark_price(f.payload,symbol,f.mono);
        event_ms=m.exchange_time_ms;engine_->on_mark_price(m);break;
    }
    case RecordKind::Heartbeat:
        ++report_.heartbeats;
        engine_->on_liveness(parse_heartbeat_stream(f.payload)=="public"?Stream::Public:Stream::Market,f.mono);
        return;
    default:throw std::logic_error("unexpected stream frame kind");
    }
    report_.streams[stream_index(f.kind)].aged_by(f.utc,event_ms,clock_estimate_);
}
void Session::consume(RawFrame& f){
    const auto start=mono_now();
    report_.queue_delay.observe(start-f.mono);
    if(const auto stream=stream_index(f.kind);stream<report_.streams.size())report_.streams[stream].arrived(f.mono);
    last_frame_ns_=f.mono;
    std::exception_ptr failed_frame;
    try{process(f);}catch(...){failed_frame=std::current_exception();}
    const auto processed=mono_now();
    report_.core_cost.observe(processed-start);
    // Recorded after parsing so the payload moves instead of being copied; a frame that
    // failed is still recorded before its error propagates.
    recorder_->append(f.kind,std::move(f.payload),f.mono,f.utc,f.ingress_seq);
    report_.record_cost.observe(mono_now()-processed);
    ++report_.frames;
    if(failed_frame)std::rethrow_exception(failed_frame);
    if(config_.on_market)config_.on_market(*engine_,f.mono);
}
void Session::drain_through(std::uint64_t watermark){
    const auto limit=steady_clock::now()+seconds(3);
    while(next_seq_<=watermark){
        if(failure_.failed())throw std::runtime_error(failure_.error());
        if(auto f=pop_next()){consume(*f);continue;}
        if(steady_clock::now()>=limit)throw std::runtime_error("ingress sequence stalled");
        wake_.wait(wake_.generation(),steady_clock::now()+milliseconds(2));
    }
}
void Session::request_snapshot(){
    snapshots_.start([this,generation=engine_->generation()]{
        SnapshotResult result;result.generation=generation;
        try{result.body=transport_.https_get(kRestHost,snapshot_path_);result.ok=true;}
        catch(const std::exception& e){result.body=e.what();}
        return result;
    });
    ++report_.snapshot_requests;next_snapshot_at_=steady_clock::now()+config_.snapshot_retry;
}
void Session::handle_snapshot(const SnapshotResult& result){
    if(rebuild_requested_ || result.generation!=engine_->generation() ||
       pub_.done.load(std::memory_order_acquire) || market_.done.load(std::memory_order_acquire))return;
    if(!result.ok){
        // A REST outage must not end a multi-day capture: back off and keep trying; the
        // bootstrap timeout rebuilds the connections if the book stays unsynced.
        ++report_.snapshot_http_failures;
        const auto doubling=std::min<std::uint64_t>(++consecutive_snapshot_failures_,6);
        next_snapshot_at_=steady_clock::now()+std::min(config_.snapshot_retry*(1<<doubling),config_.reconnect_max);
        return;
    }
    consecutive_snapshot_failures_=0;
    // Every frame accepted before the response reaches the book first. Timestamp the
    // actual offer to the core, which may be delayed by queue draining.
    drain_through(clock_.issued());
    if(rebuild_requested_)return;
    const auto offered_mono=mono_now(),offered_utc=utc_now();
    recorder_->append(RecordKind::DepthSnapshot,result.body,offered_mono,offered_utc);
    const auto started=mono_now();
    const auto status=engine_->on_snapshot(parse_depth_snapshot(result.body,engine_->grid()),offered_mono);
    report_.snapshot_cost.observe(mono_now()-started);
    ++report_.bridge_results[static_cast<std::size_t>(status)];
    if(status==BridgeStatus::Failed){
        // A bridge that breaks the pu chain or an invalid snapshot is a data fault like any
        // other gap: rebuild on new connections instead of ending the capture.
        rebuild_requested_=true;++report_.depth_resyncs;
        last_depth_error_=engine_->book().error();
        return;
    }
    if(status==BridgeStatus::SnapshotTooOld)next_snapshot_at_=steady_clock::now()+config_.snapshot_retry;
}
ClockResult Session::sample_clock() const {
    ClockResult best;
    for(int i=0;i<kClockSamples;++i){
        try{
            ClockSample s;
            s.request_utc_ns=utc_now();
            const auto body=transport_.https_get(kRestHost,"/fapi/v1/time");
            s.response_utc_ns=utc_now();
            const auto server=json_member(body,"serverTime");
            if(server.empty())throw std::runtime_error("serverTime missing");
            s.server_ms=json_i64(server);
            (void)estimate_clock(s);
            if(!best.ok || s.response_utc_ns-s.request_utc_ns<best.sample.response_utc_ns-best.sample.request_utc_ns){
                best.ok=true;best.sample=s;
            }
        }catch(const std::exception& e){best.error=e.what();}
    }
    return best;
}
void Session::handle_clock(const ClockResult& result){
    if(!result.ok){++report_.clock_failures;return;}
    recorder_->append(RecordKind::ClockSync,clock_sync_payload(result.sample),mono_now(),utc_now());
    clock_estimate_=estimate_clock(result.sample);
    clock_estimate_.samples=++clock_samples_;
    report_.clock=clock_estimate_;
}
void Session::stop_readers(){
    pub_.thread.request_stop();market_.thread.request_stop();
    while(!pub_.done.load(std::memory_order_acquire) || !market_.done.load(std::memory_order_acquire)){
        const auto seen=wake_.generation();
        bool progressed=false;
        while(auto f=pop_next()){consume(*f);progressed=true;}
        if(!progressed)wake_.wait(seen,steady_clock::now()+kMaxWait);
    }
    if(pub_.thread.joinable())pub_.thread.join();
    if(market_.thread.joinable())market_.thread.join();
    while(auto f=pop_next())consume(*f);
    if(failure_.failed())throw std::runtime_error(failure_.error());
    if(next_seq_!=clock_.issued()+1)throw std::runtime_error("ingress sequence stalled during reconnect");
}
// Stops both connections, records the generation boundary and rebuilds the book from a
// fresh snapshot on new connections. Failures back off from reconnect_initial.
void Session::rotate(std::string_view reason,bool delayed){
    stop_readers();
    const auto next_generation=engine_->generation()+1;
    recorder_->append(RecordKind::Control,reconnect_control_payload(next_generation,reason),mono_now(),utc_now());
    engine_->reconnect();++report_.reconnects;reconnects_seen_.store(report_.reconnects,std::memory_order_relaxed);
    const auto known=std::find(kReconnectReasons.begin(),kReconnectReasons.end(),reason);
    if(known!=kReconnectReasons.end())++report_.reconnects_by_reason[static_cast<std::size_t>(known-kReconnectReasons.begin())];
    rebuild_requested_=false;generation_synced_=false;
    generation_depth_frames_=0;bootstrap_deadline_.reset();
    consecutive_snapshot_failures_=0;next_snapshot_at_=steady_clock::now();
    run_state_.store(static_cast<int>(RunState::Bootstrap),std::memory_order_relaxed);
    const auto finished=[&]{
        return interrupted_.load() || disk_low_.load() || recorder_->failed() || steady_clock::now()>=deadline_;
    };
    if(delayed){
        const auto until=std::min(deadline_,steady_clock::now()+reconnect_delay_);
        reconnect_delay_=std::min(reconnect_delay_*2,config_.reconnect_max);
        while(!finished() && steady_clock::now()<until){
            const auto seen=wake_.generation();
            wake_.wait(seen,std::min(until,steady_clock::now()+kMaxWait));
        }
    }
    if(!finished()){
        start_reader(pub_);start_reader(market_);
        epoch_started_=steady_clock::now();
    }
}
// Off the core thread: free-space checks and progress output.
void Session::monitor(std::stop_token stop){
    auto next_disk=steady_clock::now()+config_.disk_check_every;
    auto next_progress=steady_clock::now()+config_.progress_every;
    while(!stop.stop_requested()){
        std::this_thread::sleep_for(milliseconds(20));
        const auto now=steady_clock::now();
        if(now>=next_disk){
            next_disk=now+config_.disk_check_every;
            try{
                const auto free=transport_.free_bytes(config_.output_path);
                free_bytes_.store(free,std::memory_order_relaxed);
                if(free<config_.min_free_bytes){disk_low_.store(true);wake_.signal();}
            }catch(const std::exception&){} // an unreadable volume shows up as a write error
        }
        if(progress_ && now>=next_progress){
            next_progress=now+config_.progress_every;
            progress_({frames_seen_.load(std::memory_order_relaxed),reconnects_seen_.load(std::memory_order_relaxed),
                       free_bytes_.load(std::memory_order_relaxed),static_cast<RunState>(run_state_.load())});
        }
    }
}
// Every setting that shapes the recording or its health judgement, fingerprinted so that
// replays can tell which configuration produced a file (design §12, §14).
std::string Session::run_info() const {
    std::random_device random;
    const auto run_id=std::to_string(utc_now())+"-"+std::to_string(random());
    const auto ms=[](milliseconds d){return std::to_string(d.count());};
    const auto config=R"({"symbol":")"+config_.symbol+R"(","stream_host":")"+std::string(kStreamHost)+
        R"(","public":")"+pub_.path+R"(","market":")"+market_.path+R"(","snapshot":")"+snapshot_path_+
        R"(","duration_ms":)"+ms(config_.duration)+R"(,"rotate_ms":)"+ms(config_.rotate_every)+
        R"(,"clock_sync_ms":)"+ms(config_.clock_sync_every)+
        R"(,"min_free_bytes":)"+std::to_string(config_.min_free_bytes)+
        R"(,"heartbeat_ms":)"+ms(config_.websocket.heartbeat_interval)+
        R"(,"heartbeat_timeout_ms":)"+ms(config_.websocket.heartbeat_timeout)+
        R"(,"snapshot_retry_ms":)"+ms(config_.snapshot_retry)+
        R"(,"reconnect_initial_ms":)"+ms(config_.reconnect_initial)+
        R"(,"reconnect_max_ms":)"+ms(config_.reconnect_max)+
        R"(,"bootstrap_timeout_ms":)"+ms(config_.bootstrap_timeout)+
        R"(,"engine":)"+engine_config_json(config_.engine)+"}";
    return R"({"format":"BEM3","version":")"+config_.version+R"(","run_id":")"+run_id+
           R"(","config":)"+config+R"(,"config_hash":")"+fingerprint(config)+R"("})";
}
CaptureReport Session::run(){
    const auto free=transport_.free_bytes(config_.output_path);
    if(free<config_.min_free_bytes)
        throw std::runtime_error("free disk space "+megabytes(free)+" MB is below the "+
                                 megabytes(config_.min_free_bytes)+" MB watermark");
    free_bytes_.store(free);
    const auto exchange=transport_.https_get(kRestHost,"/fapi/v1/exchangeInfo");
    engine_=std::make_unique<MarketEngine>(parse_instrument_rules(exchange,config_.symbol),config_.engine);
    recorder_=std::make_unique<AsyncRecorder>(config_.output_path);
    recorder_->append(RecordKind::RunInfo,run_info(),mono_now(),utc_now());
    recorder_->append(RecordKind::ExchangeInfo,exchange,mono_now(),utc_now());
    // A first clock sample before any stream frame, so every message age is corrected.
    handle_clock(sample_clock());
    start_reader(pub_);start_reader(market_);
    monitor_=std::jthread([this](std::stop_token stop){monitor(stop);});

    deadline_=steady_clock::now()+config_.duration;
    epoch_started_=steady_clock::now();next_snapshot_at_=epoch_started_;
    next_clock_at_=epoch_started_+config_.clock_sync_every;
    auto next_state_update=steady_clock::now();
    while(!failure_.failed() && !recorder_->failed() && !interrupted_.load() && !disk_low_.load() &&
          steady_clock::now()<deadline_){
        const auto seen=wake_.generation();
        bool progressed=false;
        // Bound each batch so snapshot completion, stop requests and health checks are
        // serviced even while the exchange keeps the queues nonempty.
        for(std::size_t batch=0;batch<256;++batch){
            auto f=pop_next();
            if(!f)break;
            consume(*f);progressed=true;
            if(rebuild_requested_)break;
        }
        if(auto result=snapshots_.take()){handle_snapshot(*result);progressed=true;}
        if(auto result=clock_job_.take()){handle_clock(*result);progressed=true;}
        const auto now=steady_clock::now();
        if(!clock_job_.running() && now>=next_clock_at_){
            clock_job_.start([this]{return sample_clock();});
            next_clock_at_=now+config_.clock_sync_every;
        }
        const auto& book=engine_->book();
        if(book.state()==DataState::Synced && !generation_synced_){generation_synced_=true;++report_.synced_generations;}
        const bool public_ended=pub_.done.load(std::memory_order_acquire);
        const bool market_ended=market_.done.load(std::memory_order_acquire);
        const bool bbo_fault=engine_->bbo_faulted();
        const bool bootstrap_expired=book.state()!=DataState::Synced && bootstrap_deadline_ && now>*bootstrap_deadline_;
        const bool scheduled=now-epoch_started_>=config_.rotate_every;
        if(public_ended || market_ended || rebuild_requested_ || bbo_fault || bootstrap_expired || scheduled){
            const std::string_view reason=rebuild_requested_?"depth_invalid":public_ended?"public_stream":
                market_ended?"market_stream":bbo_fault?"bbo_mismatch":bootstrap_expired?"bootstrap_timeout":"scheduled";
            rotate(reason,reason!="scheduled");
            continue;
        }
        if(book.state()==DataState::Synced){
            bootstrap_deadline_.reset();reconnect_delay_=config_.reconnect_initial;
        }else if(generation_depth_frames_>0){
            if(!bootstrap_deadline_)bootstrap_deadline_=now+config_.bootstrap_timeout;
            if(book.awaiting_snapshot() && !snapshots_.running() && now>=next_snapshot_at_)request_snapshot();
        }
        frames_seen_.store(report_.frames,std::memory_order_relaxed);
        if(now>=next_state_update){
            run_state_.store(static_cast<int>(engine_->health(mono_now()).state),std::memory_order_relaxed);
            next_state_update=now+milliseconds(100);
        }
        if(!progressed)wake_.wait(seen,std::min(deadline_,now+kMaxWait));
    }
    report_.stop=interrupted_.load()?CaptureStop::Interrupted:
                 disk_low_.load()?CaptureStop::DiskLow:CaptureStop::Duration;
    stop_readers();
    monitor_.request_stop();
    if(monitor_.joinable())monitor_.join();
    recorder_->close();

    const auto& book=engine_->book();
    report_.synced=book.state()==DataState::Synced;
    report_.signal_at_last_frame=engine_->health(last_frame_ns_).reason;
    report_.update_id=book.last_update_id();
    report_.stale_events_dropped=book.stale_events_dropped();
    report_.pruned_levels=book.pruned_levels();
    report_.bbo_checks=engine_->bbo_checks();report_.bbo_mismatches=engine_->bbo_mismatches();
    report_.free_bytes=free_bytes_.load();
    report_.public_ws=pub_.stats;report_.market_ws=market_.stats;
    return report_;
}
}

std::string_view capture_stop_name(CaptureStop stop) noexcept {
    switch(stop){
    case CaptureStop::Duration:return "duration";
    case CaptureStop::Interrupted:return "interrupted";
    case CaptureStop::DiskLow:return "disk_low";
    }
    return "unknown";
}
bool CaptureReport::clean() const noexcept {
    return synced && depth_resyncs==0 && bbo_mismatches==0 && stop!=CaptureStop::DiskLow;
}
int CaptureReport::exit_code() const noexcept {
    return clean()?0:synced_generations>0?3:2;
}
CaptureReport run_capture(const CaptureConfig& config,const CaptureTransport& transport,
                          const std::atomic<bool>& interrupted,
                          const std::function<void(const CaptureProgress&)>& progress){
    Session session(config,transport,interrupted,progress);
    return session.run();
}
} // namespace bem
