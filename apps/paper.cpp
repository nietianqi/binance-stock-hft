#include "bem/paper.hpp"
#include "bem/player.hpp"
#include "report_util.hpp"
#include <array>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
// One broker per queue model, fed the same market and the same single order.
struct Run {
    const char* model;
    bem::QueueModel queue;
    std::unique_ptr<bem::PaperBroker> broker;
    std::string cancel_reason;
};
}

int main(int argc,char** argv) {
    if(argc<6){
        std::cerr<<"usage: bem_paper SYMBOL recording.bem buy|sell best|PRICE QUANTITY [--ack-ms=20] [--cancel-ms=20]"
                   " [--liveness-ms=N] [--depth-lag-ms=N] [--stabilize-ms=N]\n"
                   "Paper-only, one order. Reports conservative, optimistic and stress fill models; the\n"
                   "order is cancelled whenever market health leaves READY (design: NO_NEW_ORDERS cancels\n"
                   "makers). For many orders and markouts use bem_backtest.\n";
        return 64;
    }
    try{
        const std::string symbol=argv[1], side_text=argv[3], price_text=argv[4];
        if(side_text!="buy" && side_text!="sell")throw std::invalid_argument("side must be buy or sell");
        const auto side=side_text=="buy"?bem::PaperSide::Buy:bem::PaperSide::Sell;
        std::int64_t ack_ns=20'000'000,cancel_ns=20'000'000;
        bem_app::EngineOverrides overrides;
        for(int i=6;i<argc;++i){
            if(overrides.parse(argv[i]))continue;
            const auto [name,value]=bem_app::split_option(argv[i]);
            if(name=="ack-ms")ack_ns=bem_app::parse_int(value,0,3'600'000,"ack-ms")*1'000'000;
            else if(name=="cancel-ms")cancel_ns=bem_app::parse_int(value,0,3'600'000,"cancel-ms")*1'000'000;
            else throw std::invalid_argument("unknown option "+std::string(argv[i]));
        }
        std::array<Run,3> runs{{{"conservative",bem::kConservativeQueue,nullptr,{}},
                                {"optimistic",bem::kOptimisticQueue,nullptr,{}},
                                {"stress",bem::kStressQueue,nullptr,{}}}};
        std::int64_t quantity=0,price=0;
        std::uint64_t submit_frame=0,events=0;
        bem::RecordingPlayer player(argv[2],symbol,overrides.adjust());
        const auto summary=player.run(
            // Resolve an ACK due before this record against the preceding book; using the
            // updated book would let a later quote retroactively reject the order.
            [&](const bem::MarketEngine& market,std::int64_t now){
                for(auto& run:runs)if(run.broker)run.broker->advance(now,market);
            },
            [&](const bem::MarketEngine& market,const bem::PlayerEvent& ev){
                ++events;
                if(!runs[0].broker){
                    quantity=market.grid().qty_steps(argv[5]);
                    if(quantity<=0)throw std::invalid_argument("quantity must be positive");
                    for(auto& run:runs)
                        run.broker=std::make_unique<bem::PaperBroker>(bem::PaperLimits{quantity,quantity,ack_ns,cancel_ns,10'000,run.queue});
                }
                if(submit_frame && (ev.invalidated || ev.boundary))
                    throw std::runtime_error("paper order cannot be reconciled across an invalid book or reconnect");
                for(auto& run:runs){
                    if(ev.trade)run.broker->on_trade(*ev.trade,market);
                    if(ev.book_changed || ev.top_changed)run.broker->on_book(market,ev.now_ns,ev.event_ns);
                    else run.broker->advance(ev.now_ns,market);
                }
                const auto health=market.health(ev.now_ns);
                if(health.state!=bem::RunState::Ready){
                    for(auto& run:runs)
                        if(run.broker->cancel_all(ev.now_ns)>0 && run.cancel_reason.empty())run.cancel_reason=health.reason;
                }else if(!submit_frame){
                    price=price_text=="best"?bem::best_price(side,market):market.grid().price_ticks(price_text);
                    for(auto& run:runs)(void)run.broker->submit(side,price,quantity,market,ev.now_ns);
                    submit_frame=events;
                }
            });
        if(!submit_frame)throw std::runtime_error("no healthy market event for paper order");
        if(summary.truncated_tail)std::cerr<<"warning: recording ends with a truncated record\n";
        const auto& market=*player.engine();
        std::cout<<"events="<<events<<" submit_event="<<submit_frame<<" side="<<side_text
                 <<" price="<<bem::format_atoms(market.grid().price_atoms(price))
                 <<" quantity_steps="<<quantity<<"\n";
        bem_app::print_engine_config(summary);
        for(const auto& run:runs){
            const auto& order=run.broker->orders().front();
            std::cout<<"model="<<run.model<<" state="<<bem::paper_state_name(order.state)
                     <<" filled_steps="<<order.filled_steps
                     <<" queue_at_submit_steps="<<order.queue_at_submit_steps
                     <<" remaining_queue_ahead_steps="<<order.queue_ahead_steps
                     <<" position_steps="<<run.broker->position_steps()
                     <<" trade_through="<<order.trade_through<<" book_cross="<<order.book_cross
                     <<" ack_book_unknown="<<order.ack_book_unknown
                     <<" cancel_reason="<<(run.cancel_reason.empty()?"-":run.cancel_reason)
                     <<" reject_reason="<<(order.reject_reason.empty()?"-":order.reject_reason)<<"\n";
        }
        return summary.truncated_tail || summary.depth_resyncs>0 || market.bbo_mismatches()>0?3:0;
    }catch(const std::exception& e){std::cerr<<"paper failed: "<<e.what()<<"\n";return 2;}
}
