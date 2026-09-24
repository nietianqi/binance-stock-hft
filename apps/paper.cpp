#include "bem/json.hpp"
#include "bem/paper.hpp"
#include "bem/record.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
struct Options {std::int64_t stale_ms{300},ack_ms{20},cancel_ms{20};};
Options parse_options(int argc,char** argv,int first){
    Options o;
    for(int i=first;i<argc;++i){
        const std::string_view arg=argv[i];
        const auto eq=arg.find('=');
        if(arg.rfind("--",0)!=0 || eq==std::string_view::npos)throw std::invalid_argument("invalid option "+std::string(arg));
        const auto name=arg.substr(2,eq-2),text=arg.substr(eq+1);
        std::int64_t value=0;
        const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),value);
        if(error!=std::errc{} || end!=text.data()+text.size() || value<0 || value>3'600'000)
            throw std::invalid_argument("invalid value for "+std::string(arg));
        if(name=="stale-ms" && value>0)o.stale_ms=value;
        else if(name=="ack-ms")o.ack_ms=value;
        else if(name=="cancel-ms")o.cancel_ms=value;
        else throw std::invalid_argument("unknown option "+std::string(arg));
    }
    return o;
}
// One broker per fill estimate, fed the same market and the same single order.
struct Run {
    const char* model;
    bem::QueueModel queue;
    std::unique_ptr<bem::PaperBroker> broker;
    std::string cancel_reason;
};
}

int main(int argc,char** argv) {
    if(argc<6){
        std::cerr<<"usage: bem_paper SYMBOL recording.bem buy|sell best|PRICE QUANTITY"
                   " [--stale-ms=300] [--ack-ms=20] [--cancel-ms=20]\n"
                   "Paper-only. Reports conservative and optimistic fill estimates; live orders are\n"
                   "cancelled whenever market health leaves READY (design: NO_NEW_ORDERS cancels makers).\n";
        return 64;
    }
    try{
        const std::string symbol=argv[1], side_text=argv[3], price_text=argv[4];
        if(side_text!="buy" && side_text!="sell")throw std::invalid_argument("side must be buy or sell");
        const auto side=side_text=="buy"?bem::PaperSide::Buy:bem::PaperSide::Sell;
        const auto options=parse_options(argc,argv,6);
        bem::EngineConfig config;config.depth_stale_ns=options.stale_ms*1'000'000;
        bem::RecordReader reader(argv[2]);bem::RawRecord record;
        std::unique_ptr<bem::MarketEngine> market;
        std::array<Run,2> runs{{{"conservative",bem::kConservativeQueue,nullptr,{}},
                                {"optimistic",bem::kOptimisticQueue,nullptr,{}}}};
        std::int64_t quantity=0,price=0,now=0;
        std::uint64_t frames=0,submit_frame=0,next_ingress_seq=1;
        while(reader.next(record)){
            if(reader.format_version()==3 && record.seq>0){
                if(record.seq!=next_ingress_seq)
                    throw std::runtime_error("recording ingress sequence gap");
                ++next_ingress_seq;
            }
            ++frames;now=std::max(now,record.receive_mono_ns);
            if(record.kind==bem::RecordKind::RunInfo)continue;
            if(record.kind==bem::RecordKind::ExchangeInfo){
                if(market)throw std::runtime_error("exchangeInfo changed inside recording");
                market=std::make_unique<bem::MarketEngine>(bem::parse_instrument_rules(record.payload,symbol),config);
                quantity=market->grid().qty_steps(argv[5]);
                if(quantity<=0)throw std::invalid_argument("quantity must be positive");
                for(auto& run:runs)
                    run.broker=std::make_unique<bem::PaperBroker>(bem::PaperLimits{quantity,quantity,
                        options.ack_ms*1'000'000,options.cancel_ms*1'000'000,10'000,run.queue});
                continue;
            }
            if(!market)throw std::runtime_error("recording lacks exchangeInfo");
            // Resolve an ACK due before this frame against the preceding book. Using the
            // just-updated book would let a later quote retroactively reject the order.
            for(auto& run:runs)run.broker->advance(record.receive_mono_ns,*market);
            const auto& grid=market->grid();
            bool book_changed=false;
            switch(record.kind){
            case bem::RecordKind::DepthSnapshot:{
                const auto status=market->on_snapshot(bem::parse_depth_snapshot(record.payload,grid),record.receive_mono_ns);
                if(status==bem::BridgeStatus::Failed)throw std::runtime_error("snapshot bridge failed: "+market->book().error());
                book_changed=status==bem::BridgeStatus::Synced;
                break;
            }
            case bem::RecordKind::DepthDelta:
                if(!market->on_depth(bem::parse_depth_delta(record.payload,symbol,grid,record.receive_mono_ns)))
                    throw std::runtime_error("depth invalid: "+market->book().error());
                book_changed=true;
                break;
            case bem::RecordKind::BookTicker:
                market->on_ticker(bem::parse_book_ticker(record.payload,symbol,grid,record.receive_mono_ns));break;
            case bem::RecordKind::AggTrade:{
                auto trade=bem::parse_agg_trade(record.payload,symbol,grid,record.receive_mono_ns);
                if(market->on_trade(trade))for(auto& run:runs)run.broker->on_trade(trade,*market);
                break;
            }
            case bem::RecordKind::Control:
                if(submit_frame)throw std::runtime_error("paper order cannot be reconciled across a capture reconnect");
                if(reader.format_version()==3 &&
                   (record.seq!=0 || bem::parse_reconnect_control(record.payload)!=market->generation()+1))
                    throw std::runtime_error("invalid reconnect generation in recording");
                market->reconnect();break;
            case bem::RecordKind::MarkPrice:
                market->on_mark_price(bem::parse_mark_price(record.payload,symbol,record.receive_mono_ns));break;
            default:break;
            }
            for(auto& run:runs){
                if(book_changed)run.broker->on_book(*market,record.receive_mono_ns);
                else run.broker->advance(record.receive_mono_ns,*market);
            }
            const auto health=market->health(now);
            if(health.state!=bem::RunState::Ready){
                for(auto& run:runs)
                    if(run.broker->cancel_all(now)>0 && run.cancel_reason.empty())run.cancel_reason=health.reason;
            }else if(!submit_frame){
                const auto& book=market->book();
                price=price_text=="best"
                    ? (side==bem::PaperSide::Buy?book.bids().front().price_ticks:book.asks().front().price_ticks)
                    : grid.price_ticks(price_text);
                for(auto& run:runs)(void)run.broker->submit(side,price,quantity,*market,now);
                submit_frame=frames;
            }
        }
        if(!market || !submit_frame)throw std::runtime_error("no healthy market event for paper order");
        if(reader.truncated_tail())std::cerr<<"warning: recording ends with a truncated record\n";
        std::cout<<"frames="<<frames<<" submit_frame="<<submit_frame<<" side="<<side_text
                 <<" price="<<bem::format_atoms(market->grid().price_atoms(price))
                 <<" quantity_steps="<<quantity<<"\n";
        for(const auto& run:runs){
            const auto& order=run.broker->orders().front();
            std::cout<<"model="<<run.model<<" state="<<bem::paper_state_name(order.state)
                     <<" filled_steps="<<order.filled_steps
                     <<" remaining_queue_ahead_steps="<<order.queue_ahead_steps
                     <<" position_steps="<<run.broker->position_steps()
                     <<" trade_through="<<order.trade_through<<" book_cross="<<order.book_cross
                     <<" ack_book_unknown="<<order.ack_book_unknown
                     <<" cancel_reason="<<(run.cancel_reason.empty()?"-":run.cancel_reason)
                     <<" reject_reason="<<(order.reject_reason.empty()?"-":order.reject_reason)<<"\n";
        }
        return reader.truncated_tail() || market->bbo_mismatches()>0?2:0;
    }catch(const std::exception& e){std::cerr<<"paper failed: "<<e.what()<<"\n";return 2;}
}
