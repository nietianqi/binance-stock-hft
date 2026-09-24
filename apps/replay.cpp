#include "bem/engine.hpp"
#include "bem/json.hpp"
#include "bem/record.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
// Reads an optional --name=N (milliseconds) argument after the positional ones.
std::int64_t option_ms(int argc,char** argv,int first,std::string_view name,std::int64_t fallback){
    for(int i=first;i<argc;++i){
        const std::string_view arg=argv[i];
        const auto prefix="--"+std::string(name)+"=";
        if(arg.rfind(prefix,0)!=0)throw std::invalid_argument("unknown option "+std::string(arg));
        std::int64_t value=0;const auto text=arg.substr(prefix.size());
        const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),value);
        if(error!=std::errc{} || end!=text.data()+text.size() || value<=0 || value>3'600'000)
            throw std::invalid_argument("invalid "+prefix+" value");
        fallback=value;
    }
    return fallback;
}
}

int main(int argc,char** argv){
    if(argc<3 || argc>4){std::cerr<<"usage: bem_replay SYMBOL recording.bem [--stale-ms=300]\n";return 64;}
    try{
        const std::string symbol=argv[1];
        bem::EngineConfig config;
        config.depth_stale_ns=option_ms(argc,argv,3,"stale-ms",300)*1'000'000;
        bem::RecordReader reader(argv[2]);bem::RawRecord record;
        std::unique_ptr<bem::MarketEngine> engine;
        std::uint64_t frames=0,depth=0,trades=0,snapshots=0,reconnects=0,next_ingress_seq=1;
        std::uint64_t depth_resyncs=0,skipped_invalid_frames=0;
        bool awaiting_reconnect=false;
        std::array<std::uint64_t,4> bridges{};
        std::int64_t now=0; // replay clock: never runs backwards across records
        std::string run_id="-";
        while(reader.next(record)){
            if(reader.format_version()==3 && record.seq>0){
                if(record.seq!=next_ingress_seq)
                    throw std::runtime_error("recording ingress sequence gap");
                ++next_ingress_seq;
            }
            ++frames;now=std::max(now,record.receive_mono_ns);
            if(record.kind==bem::RecordKind::RunInfo){
                if(auto id=bem::json_member(record.payload,"run_id");!id.empty())run_id=std::string(bem::json_string(id));
                continue;
            }
            if(record.kind==bem::RecordKind::ExchangeInfo){
                if(engine)throw std::runtime_error("exchangeInfo changed inside recording");
                engine=std::make_unique<bem::MarketEngine>(bem::parse_instrument_rules(record.payload,symbol),config);
                continue;
            }
            if(!engine)throw std::runtime_error("recording lacks initial exchangeInfo");
            if(awaiting_reconnect && record.kind!=bem::RecordKind::Control){
                ++skipped_invalid_frames;continue;
            }
            const auto& grid=engine->grid();
            switch(record.kind){
            case bem::RecordKind::DepthSnapshot:{
                ++snapshots;
                const auto status=engine->on_snapshot(bem::parse_depth_snapshot(record.payload,grid),record.receive_mono_ns);
                ++bridges[static_cast<std::size_t>(status)];
                if(status==bem::BridgeStatus::Failed)throw std::runtime_error("snapshot bridge failed: "+engine->book().error());
                break;
            }
            case bem::RecordKind::DepthDelta:
                ++depth;
                if(!engine->on_depth(bem::parse_depth_delta(record.payload,symbol,grid,record.receive_mono_ns))){
                    if(reader.format_version()!=3)throw std::runtime_error("depth invalid: "+engine->book().error());
                    awaiting_reconnect=true;++depth_resyncs;
                }
                break;
            case bem::RecordKind::BookTicker:
                engine->on_ticker(bem::parse_book_ticker(record.payload,symbol,grid,record.receive_mono_ns));break;
            case bem::RecordKind::AggTrade:
                ++trades;(void)engine->on_trade(bem::parse_agg_trade(record.payload,symbol,grid,record.receive_mono_ns));break;
            case bem::RecordKind::MarkPrice:
                engine->on_mark_price(bem::parse_mark_price(record.payload,symbol,record.receive_mono_ns));break;
            case bem::RecordKind::Control:
                if(reader.format_version()==3 &&
                   (record.seq!=0 || bem::parse_reconnect_control(record.payload)!=engine->generation()+1))
                    throw std::runtime_error("invalid reconnect generation in recording");
                engine->reconnect();awaiting_reconnect=false;++reconnects;break;
            default:break;
            }
        }
        if(!engine)throw std::runtime_error("empty recording");
        if(reader.truncated_tail())std::cerr<<"warning: recording ends with a truncated record; replayed the complete prefix\n";
        const auto& book=engine->book();
        const auto h=engine->health(now);
        std::cout<<"format=BEM"<<reader.format_version()<<" run_id="<<run_id<<" frames="<<frames
                 <<" depth="<<depth<<" trades="<<trades<<" update_id="<<h.depth_update_id
                 <<" book="<<(book.state()==bem::DataState::Synced?"SYNCED":"INVALID")
                 <<" reconnects="<<reconnects
                 <<" signal_at_last_frame="<<h.reason<<" truncated_tail="<<reader.truncated_tail()<<"\n";
        std::cout<<"snapshots="<<snapshots<<" synced="<<bridges[0]<<" awaiting_events="<<bridges[1]
                 <<" too_old="<<bridges[2]<<" stale_events_dropped="<<book.stale_events_dropped()
                 <<" pruned_levels="<<book.pruned_levels()
                 <<" bbo_checks="<<engine->bbo_checks()<<" bbo_mismatches="<<engine->bbo_mismatches()<<"\n";
        std::cout<<"depth_resyncs="<<depth_resyncs<<" skipped_invalid_frames="<<skipped_invalid_frames<<"\n";
        if(h.features.valid)
            std::cout<<"spread_ticks="<<h.features.spread_ticks<<" spread_bps="<<h.features.spread_bps
                     <<" microprice_ticks="<<h.features.microprice_ticks
                     <<" obi_top5="<<(h.features.obi_valid[2]?std::to_string(h.features.obi[2]):"invalid")<<"\n";
        // A quiet symbol can make the final feature snapshot stale without making the
        // recorded depth sequence corrupt. Report health separately.
        return book.state()==bem::DataState::Synced && !reader.truncated_tail() &&
               !awaiting_reconnect && depth_resyncs==0 && engine->bbo_mismatches()==0?0:2;
    }catch(const std::exception& e){std::cerr<<"replay failed: "<<e.what()<<"\n";return 2;}
}
