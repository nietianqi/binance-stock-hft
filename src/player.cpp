#include "bem/player.hpp"
#include "bem/json.hpp"
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>

namespace bem {
RecordingPlayer::RecordingPlayer(std::string path,std::string symbol,Adjust adjust)
    :path_(std::move(path)),symbol_(std::move(symbol)),adjust_(std::move(adjust)) {}

PlayerSummary RecordingPlayer::run(const Before& before,const After& after){
    PlayerSummary s;
    RecordReader reader(path_);RawRecord record;
    std::optional<EngineConfig> recorded;
    std::uint64_t next_ingress_seq=1;
    std::int64_t now=0;
    bool generation_synced=false;
    engine_.reset();
    while(reader.next(record)){
        if(reader.format_version()==3 && record.seq>0){
            if(record.seq!=next_ingress_seq)throw std::runtime_error("recording ingress sequence gap");
            ++next_ingress_seq;
        }
        ++s.frames;now=std::max(now,record.receive_mono_ns);
        if(record.kind==RecordKind::RunInfo){
            if(auto id=json_member(record.payload,"run_id");!id.empty())s.run_id=std::string(json_string(id));
            if(auto hash=json_member(record.payload,"config_hash");!hash.empty())s.config_hash=std::string(json_string(hash));
            if(auto config=json_member(record.payload,"config");!config.empty())
                if(auto engine=json_member(config,"engine");!engine.empty())recorded=parse_engine_config(engine);
            continue;
        }
        if(record.kind==RecordKind::ClockSync){
            s.clock=estimate_clock(parse_clock_sync(record.payload));
            s.clock.samples=++s.clock_syncs;
            continue;
        }
        if(record.kind==RecordKind::ExchangeInfo){
            if(engine_)throw std::runtime_error("exchangeInfo changed inside recording");
            s.recorded_config=recorded.has_value();
            s.config=recorded.value_or(EngineConfig{});
            if(adjust_)adjust_(s.config);
            engine_=std::make_unique<MarketEngine>(parse_instrument_rules(record.payload,symbol_),s.config);
            continue;
        }
        if(!engine_)throw std::runtime_error("recording lacks initial exchangeInfo");
        const auto stream=stream_index(record.kind);
        if(stream<s.streams.size())s.streams[stream].arrived(record.receive_mono_ns);
        if(s.awaiting_reconnect && record.kind!=RecordKind::Control){++s.skipped_invalid_frames;continue;}
        if(before)before(*engine_,now);
        auto& engine=*engine_;
        const auto& grid=engine.grid();
        const auto top_before=engine.top().update_id;
        const bool bem3=reader.format_version()==3;
        PlayerEvent ev;ev.record=&record;ev.now_ns=now;
        AggTrade trade;
        std::int64_t event_ms=0;
        const auto invalid=[&](const std::string& what){
            if(!bem3)throw std::runtime_error(what+engine.book().error());
            s.awaiting_reconnect=true;++s.depth_resyncs;ev.invalidated=true;
        };
        switch(record.kind){
        case RecordKind::DepthSnapshot:{
            ++s.snapshots;
            const auto status=engine.on_snapshot(parse_depth_snapshot(record.payload,grid),record.receive_mono_ns);
            ++s.bridges[static_cast<std::size_t>(status)];
            if(status==BridgeStatus::Failed)invalid("snapshot bridge failed: ");
            ev.book_changed=status==BridgeStatus::Synced;
            break;
        }
        case RecordKind::DepthDelta:{
            ++s.depth;
            auto d=parse_depth_delta(record.payload,symbol_,grid,record.receive_mono_ns);
            align_event_time(d,record.receive_utc_ns,s.clock);
            event_ms=d.exchange_time_ms;ev.event_ns=d.event_mono_ns;
            if(engine.on_depth(d))ev.book_changed=true;else invalid("depth invalid: ");
            break;
        }
        case RecordKind::BookTicker:{
            auto t=parse_book_ticker(record.payload,symbol_,grid,record.receive_mono_ns);
            align_event_time(t,record.receive_utc_ns,s.clock);
            event_ms=t.exchange_time_ms;ev.event_ns=t.event_mono_ns;
            engine.on_ticker(t);
            break;
        }
        case RecordKind::AggTrade:
            ++s.trades;
            trade=parse_agg_trade(record.payload,symbol_,grid,record.receive_mono_ns);
            align_event_time(trade,record.receive_utc_ns,s.clock);
            event_ms=trade.event_time_ms;
            if(engine.on_trade(trade))ev.trade=&trade;
            break;
        case RecordKind::MarkPrice:{
            const auto m=parse_mark_price(record.payload,symbol_,record.receive_mono_ns);
            event_ms=m.exchange_time_ms;engine.on_mark_price(m);
            break;
        }
        case RecordKind::Heartbeat:
            ++s.heartbeats;
            engine.on_liveness(parse_heartbeat_stream(record.payload)=="public"?Stream::Public:Stream::Market,
                               record.receive_mono_ns);
            break;
        case RecordKind::Control:
            if(bem3 && (record.seq!=0 || parse_reconnect_control(record.payload)!=engine.generation()+1))
                throw std::runtime_error("invalid reconnect generation in recording");
            engine.reconnect();s.awaiting_reconnect=false;++s.reconnects;generation_synced=false;ev.boundary=true;
            break;
        default:break;
        }
        ev.top_changed=engine.top().update_id!=top_before;
        if(stream<s.streams.size())s.streams[stream].aged_by(record.receive_utc_ns,event_ms,s.clock);
        if(!generation_synced && engine.book().state()==DataState::Synced){generation_synced=true;++s.synced_generations;}
        if(after)after(engine,ev);
    }
    if(!engine_)throw std::runtime_error("empty recording");
    s.format_version=reader.format_version();
    s.truncated_tail=reader.truncated_tail();
    return s;
}
} // namespace bem
