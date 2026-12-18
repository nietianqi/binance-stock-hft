#include "bem/live_trader.hpp"
#include "bem/json.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
#include <stdexcept>

namespace bem {
namespace {
using Clock=std::chrono::steady_clock;
std::string checked_body(const HttpResponse& response,std::string_view operation){
    if(response.status!=200){
        std::string reason=std::string(operation)+" HTTP "+std::to_string(response.status);
        if(response.used_weight_1m>=0)reason+=" weight_1m="+std::to_string(response.used_weight_1m);
        if(response.retry_after_seconds>=0)reason+=" retry_after_s="+std::to_string(response.retry_after_seconds);
        throw std::runtime_error(reason);
    }
    return response.body;
}
std::int64_t steady_ns(){
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
std::int64_t absolute(std::int64_t v){
    if(v==std::numeric_limits<std::int64_t>::min())throw std::runtime_error("risk integer overflow");
    return v<0?-v:v;
}
std::int64_t add_checked(std::int64_t a,std::int64_t b){
    if((b>0&&a>std::numeric_limits<std::int64_t>::max()-b)||
       (b<0&&a<std::numeric_limits<std::int64_t>::min()-b))
        throw std::runtime_error("risk integer overflow");
    return a+b;
}
std::int64_t ceil_notional(std::int64_t price,std::int64_t qty){
    if(price<0||qty<0)throw std::runtime_error("negative order notional");
    const auto v=std::ceil(static_cast<long double>(price)*static_cast<long double>(qty)/kAtomScale);
    if(v>static_cast<long double>(std::numeric_limits<std::int64_t>::max()-1))
        throw std::runtime_error("risk notional overflow");
    return static_cast<std::int64_t>(v)+1; // one atom cushions floating rounding
}
std::int64_t atoms_field(std::string_view body,std::string_view name){
    const auto value=json_member(body,name);
    if(value.empty())throw std::runtime_error("Binance response missing field");
    return parse_atoms(json_string(value));
}
std::int64_t quantity_steps(std::int64_t qty_atoms,const Grid& grid){
    if(qty_atoms%grid.step_atoms)throw std::runtime_error("position is off exchange grid");
    return qty_atoms/grid.step_atoms;
}
bool terminal(std::string_view s){
    return s=="FILLED"||s=="CANCELED"||s=="EXPIRED"||s=="EXPIRED_IN_MATCH"||s=="REJECTED";
}
}
std::int64_t LiveTrader::utc_ms(){
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
LiveTrader::LiveTrader(BinanceRest rest,LiveRiskLimits limits,std::string symbol,Grid grid,
                       TouchQuoterConfig strategy_config,std::string state_path,
                       PrivateTransport private_transport,
                       std::shared_ptr<LiveLedger> shared_ledger,bool multi_session,
                       std::shared_ptr<LiveIncomeCache> income_cache,
                       std::shared_ptr<LiveOrderBudget> order_budget)
    :rest_(std::move(rest)),private_transport_(std::move(private_transport)),
     limits_(std::move(limits)),symbol_(std::move(symbol)),grid_(grid),
     strategy_(strategy_config),ledger_(shared_ledger?std::move(shared_ledger):
         std::make_shared<LiveLedger>(std::move(state_path),limits_)),
     income_cache_(std::move(income_cache)),order_budget_(std::move(order_budget)),
     multi_session_(multi_session){
    if(!private_transport_||!limits_.enabled||
       std::find(limits_.symbols.begin(),limits_.symbols.end(),symbol_)==limits_.symbols.end()||
       strategy_.config().min_net_exit_bps<=0||
       !strategy_.config().live_managed_opening_orders)
        throw std::invalid_argument("live risk configuration must allow the active symbol");
    grid_.validate();
    std::random_device random;
    const std::uint64_t nonce=(static_cast<std::uint64_t>(random())<<32)|random();
    constexpr char hex[]="0123456789abcdef";
    run_prefix_="bem";
    for(int shift=60;shift>=0;shift-=4)run_prefix_+=hex[(nonce>>shift)&15];
}
LiveTrader::~LiveTrader(){shutdown();}
void LiveTrader::set_fault(std::string reason){
    fault_=true;
    {
        std::lock_guard lock(mutex_);
        if(fault_reason_.empty())fault_reason_=std::move(reason);
    }
    work_ready_.notify_one();
}
std::string LiveTrader::fault_reason() const{
    std::lock_guard lock(mutex_);return fault_reason_;
}
bool LiveTrader::wait_for_work(std::chrono::milliseconds timeout){
    std::unique_lock lock(mutex_);
    return work_ready_.wait_for(lock,timeout,[this]{
        return !events_.empty()||!actions_.empty()||private_failed_.load()||fault_.load();
    });
}
bool LiveTrader::flat_for_rotation() const{
    std::lock_guard lock(mutex_);
    return !fault_&&snapshot_known_&&Clock::now()-last_refresh_<std::chrono::seconds(2)&&
           account_.positions.empty()&&account_.orders.empty()&&
           !active_[0]&&!active_[1]&&!pending_place_&&actions_.empty()&&
           !ledger_->unknown_orders();
}
void LiveTrader::start(){
    rest_.sync_time();
    // A prior POST or emergency close can finish after our last ACK query. Reuse
    // its durable client ID and only clear the intent after a terminal venue status.
    const auto pending=ledger_->pending_orders();
    for(const auto& id:pending){
        bool found=false;
        for(const auto& candidate:limits_.symbols){
            const auto response=rest_.find_order(candidate,id);
            if((response.status==400||response.status==404)&&
               binance_error_code(response)==-2013)continue;
            const auto status=checked_body(response,"reconcile prior order");
            if(json_string(json_member(status,"clientOrderId"))!=id||
               !terminal(json_string(json_member(status,"status"))))
                throw std::runtime_error("unresolved prior order: reconciliation required");
            found=true;break;
        }
        if(!found)throw std::runtime_error("prior order not found on allowlisted symbols");
        ledger_->resolve_order(id);
    }
    const auto listen=checked_body(rest_.create_listen_key(),"private listen key");
    listen_key_=std::string(json_string(json_member(listen,"listenKey")));
    if(listen_key_.size()<32||listen_key_.size()>128||listen_key_.find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789")!=std::string::npos)
        throw std::runtime_error("invalid private listen key");
    WebSocketOptions options;
    options.heartbeat_interval=std::chrono::milliseconds(0);
    options.on_connected=[this]{private_connected_=true;};
    private_thread_=std::jthread([this,options](std::stop_token stop){
        try{
            private_transport_("fstream.binance.com","/private/ws/"+listen_key_,stop,
                [this](std::string_view raw){
                    auto event=parse_private_event(raw);
                    if(event.kind==PrivateEventKind::ListenKeyExpired){
                        private_failed_=true;work_ready_.notify_one();return;
                    }
                    std::lock_guard lock(mutex_);
                    if(events_.size()>=1024){private_failed_=true;work_ready_.notify_one();return;}
                    events_.push_back(std::move(event));
                    work_ready_.notify_one();
                },options,nullptr);
        }catch(...){if(!stop.stop_requested())private_failed_=true;}
        private_connected_=false;
        work_ready_.notify_one();
    });
    const auto deadline=Clock::now()+std::chrono::seconds(10);
    while(!private_connected_&&!private_failed_&&Clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if(!private_connected_||private_failed_)throw std::runtime_error("private stream unavailable");
    startup_recovery_=true;
    refresh(true);
    startup_recovery_=false;
    const auto own_positions=std::count_if(account_.positions.begin(),account_.positions.end(),
        [&](const auto& p){return p.symbol==symbol_;});
    const auto own_orders=std::count_if(account_.orders.begin(),account_.orders.end(),
        [&](const auto& o){return o.symbol==symbol_;});
    for(const auto& position:account_.positions){
        if(std::find(limits_.symbols.begin(),limits_.symbols.end(),position.symbol)==limits_.symbols.end()||
           !position.isolated)
            throw std::runtime_error("position outside isolated managed symbols");
    }
    if(!account_.can_trade||!account_.single_asset||!account_.one_way||
       own_positions>1||own_orders>1||
       (own_positions==0&&own_orders!=0)||
       (own_orders!=0&&adopted_client_id_.empty())||leverage_<=0||
       leverage_>limits_.max_leverage)
        throw std::runtime_error("live startup account preflight failed");
    refresh_income();
    const auto day=utc_ms()/86'400'000;
    if(ledger_->known_day()){
        if(day<ledger_->utc_day()||day-ledger_->utc_day()>89)
            throw std::runtime_error("cumulative loss history cannot be reconciled");
        prior_cumulative_=ledger_->cumulative_pnl_atoms()-ledger_->daily_pnl_atoms();
        for(auto d=ledger_->utc_day();d<day;++d)
            prior_cumulative_=add_checked(prior_cumulative_,
                income_between(d*86'400'000,(d+1)*86'400'000-1));
    }
    wallet_at_start_=account_.wallet_atoms;
    daily_income_at_start_=last_confirmed_income_;
    ledger_->establish_day(day,account_.positions.empty(),last_confirmed_income_);
    ledger_->observe(day,last_confirmed_income_,add_checked(prior_cumulative_,last_confirmed_income_));
    last_keepalive_=Clock::now();
    started_at_=Clock::now();last_market_ns_=steady_ns();
    if((ledger_->hard_stop()||ledger_->cumulative_stop())&&account_.positions.empty())
        throw std::runtime_error("persisted loss hard stop is active");
    (void)checked_body(rest_.countdown_cancel_all(symbol_,30'000),"dead-man cancel timer");
    last_deadman_=Clock::now();
    owns_orders_=true;
    if(own_positions!=0){
        preserve_profit_exit();
        if(fault_)throw std::runtime_error(fault_reason());
    }
}
void LiveTrader::refresh_income(){
    const auto end=utc_ms();
    const auto start=(end/86'400'000)*86'400'000;
    if(income_cache_&&income_cache_->day_start_ms==start&&
       Clock::now()-income_cache_->updated_at<std::chrono::seconds(10)){
        last_confirmed_income_=income_cache_->daily_income_atoms;
    }else{
        last_confirmed_income_=income_between(start,end);
        if(income_cache_){
            income_cache_->day_start_ms=start;
            income_cache_->daily_income_atoms=last_confirmed_income_;
            income_cache_->updated_at=Clock::now();
        }
    }
    last_income_=Clock::now();income_dirty_=false;
}
std::int64_t LiveTrader::income_between(std::int64_t start,std::int64_t end){
    std::int64_t total=0;
    for(int page=1;page<=100;++page){
        const auto data=checked_body(rest_.income(start,end,page),"income history");
        const auto rows=json_array_elements(data,1000);
        for(const auto row:rows){
            if(json_string(json_member(row,"asset"))!="USDT")continue;
            const auto kind=json_string(json_member(row,"incomeType"));
            const auto amount=atoms_field(row,"income");
            const bool trade_income=kind=="REALIZED_PNL"||kind=="FUNDING_FEE"||
                kind=="COMMISSION"||kind=="COMMISSION_REBATE"||kind=="INSURANCE_CLEAR";
            // Unrecognized positive cash flows cannot offset trading loss. Unknown
            // negative flows are included conservatively; transfers trigger a stop.
            if(trade_income||amount<0)total=add_checked(total,amount);
        }
        if(rows.size()<1000)return total;
    }
    throw std::runtime_error("income history pagination exceeded");
}
void LiveTrader::refresh(bool all_orders){
    const bool config_due=!config_known_||Clock::now()-last_config_refresh_>std::chrono::seconds(30);
    const auto account=checked_body(rest_.account(),"account snapshot");
    const auto mode=config_due?checked_body(rest_.position_mode(),"position mode"):mode_json_;
    const auto positions=checked_body(rest_.positions(),"positions");
    const auto orders=checked_body(rest_.open_orders(all_orders?std::string_view{}:symbol_),"open orders");
    auto snapshot=parse_binance_account(account,mode,positions,orders);
    auto leverage=leverage_;
    if(config_due){
        const auto settings=checked_body(rest_.symbol_config(symbol_),"symbol configuration");
        const auto entries=json_array_elements(settings,2);
        if(entries.size()!=1||json_string(json_member(entries[0],"marginType"))!="ISOLATED")
            throw std::runtime_error("isolated margin configuration lost");
        leverage=json_i64(json_member(entries[0],"leverage"));
        verified_isolated_.clear();
        verified_isolated_.insert(symbol_);
    }
    if(leverage<=0||leverage>limits_.max_leverage)throw std::runtime_error("leverage limit violated");
    for(auto& position:snapshot.positions){
        if(std::find(limits_.symbols.begin(),limits_.symbols.end(),position.symbol)==limits_.symbols.end())
            throw std::runtime_error("position outside managed symbols");
        if(!verified_isolated_.contains(position.symbol)){
            const auto settings=checked_body(rest_.symbol_config(position.symbol),
                "position symbol configuration");
            const auto entries=json_array_elements(settings,2);
            if(entries.size()!=1||
               json_string(json_member(entries[0],"symbol"))!=position.symbol||
               json_string(json_member(entries[0],"marginType"))!="ISOLATED"||
               json_i64(json_member(entries[0],"leverage"))>limits_.max_leverage)
                throw std::runtime_error("position outside isolated risk configuration");
            verified_isolated_.insert(position.symbol);
        }
        position.isolated=true;
    }
    if(!fees_known_||config_due){
        const auto fees=checked_body(rest_.commission_rate(symbol_),"actual commission rate");
        const auto maker=atoms_field(fees,"makerCommissionRate");
        const auto taker=atoms_field(fees,"takerCommissionRate");
        if(maker<0||maker>=kAtomScale||taker<0||taker>=kAtomScale)
            throw std::runtime_error("invalid actual commission rate");
        maker_fee_atoms_.store(maker,std::memory_order_release);
        taker_fee_atoms_.store(taker,std::memory_order_release);
        fees_known_=true;
    }
    // A REST open-order list can race the new-order ACK. Query a missing order by
    // its unique client ID before treating it as terminal.
    std::vector<std::string> absent;
    {
        std::lock_guard lock(mutex_);
        for(const auto& a:active_)if(a&&!a->client_id.empty()&&
            std::none_of(snapshot.orders.begin(),snapshot.orders.end(),[&](const auto& o){
                return o.client_id==a->client_id;
            }))absent.push_back(a->client_id);
    }
    for(const auto& id:absent){
        HttpResponse response;
        for(int poll=0;poll<4;++poll){
            response=rest_.find_order(symbol_,id);
            if(response.status!=400&&response.status!=404)break;
            if(poll<3)std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        const auto status=checked_body(response,"query missing order");
        const auto result=json_string(json_member(status,"status"));
        if(terminal(result))continue;
        if(result!="NEW"&&result!="PARTIALLY_FILLED")
            throw std::runtime_error("unexpected queried order status after open-order snapshot");
        // The openOrders snapshot can lag a successful new-order ACK. The
        // individual order query still shows active exposure: include it in
        // the conservative risk snapshot and keep its active slot occupied.
        if(json_string(json_member(status,"clientOrderId"))!=id||
           json_string(json_member(status,"symbol"))!=symbol_)
            throw std::runtime_error("queried open order identity mismatch");
        const auto single=parse_binance_account(account,mode,positions,"["+status+"]");
        if(single.orders.size()!=1||single.orders.front().price_atoms<=0||
           single.orders.front().quantity_atoms<=0||
           (single.orders.front().side!="BUY"&&single.orders.front().side!="SELL"))
            throw std::runtime_error("queried open order invalid");
        snapshot.orders.push_back(single.orders.front());
        snapshot.open_orders=snapshot.orders.size();
    }
    {
        std::lock_guard lock(mutex_);
        account_=std::move(snapshot);
        leverage_=leverage;
        snapshot_known_=true;
        last_refresh_=Clock::now();
        if(config_due){mode_json_=mode;config_known_=true;last_config_refresh_=last_refresh_;}
        if(all_orders)last_full_refresh_=last_refresh_;
    }
    reconcile_active();
}
void LiveTrader::reconcile_active(){
    std::lock_guard lock(mutex_);
    for(const auto& order:account_.orders){
        if(order.symbol!=symbol_){
            if(std::find(limits_.symbols.begin(),limits_.symbols.end(),order.symbol)==limits_.symbols.end()||
               order.client_id.rfind("bem",0)!=0)
                throw std::runtime_error("external open order outside managed symbols");
            continue;
        }
        const bool ours=std::any_of(active_.begin(),active_.end(),[&](const auto& a){
            return a && a->client_id==order.client_id;
        });
        if(!ours){
            if(!startup_recovery_||active_[0].has_value()||active_[1].has_value()||
               std::count_if(account_.positions.begin(),account_.positions.end(),
                   [&](const auto& p){return p.symbol==symbol_;})!=1||!order.reduce_only||
               order.client_id.rfind("bem",0)!=0||
               order.price_atoms<=0||order.price_atoms%grid_.tick_atoms)
                throw std::runtime_error("unrecognized open order in account");
            const auto& p=*std::find_if(account_.positions.begin(),account_.positions.end(),
                [&](const auto& p){return p.symbol==symbol_;});
            const bool long_position=p.quantity_atoms>0;
            if(p.symbol!=symbol_||order.side!=(long_position?"SELL":"BUY")||
               order.quantity_atoms-order.executed_atoms!=absolute(p.quantity_atoms))
                throw std::runtime_error("recovered exit does not match position");
            const auto fee=order.time_in_force=="GTX"
                ?maker_fee_atoms_.load(std::memory_order_acquire)
                :taker_fee_atoms_.load(std::memory_order_acquire);
            if(fee<0||!(order.time_in_force=="GTX"||order.time_in_force=="GTC"))
                throw std::runtime_error("recovered exit fee or order type unknown");
            // Adopt the old order so startup can cancel and reprice it if a fee
            // change moved the net profit floor above its resting price.
            Active adopted;
            adopted.client_id=order.client_id;adopted.paper.id=next_order_++;
            adopted.paper.side=long_position?PaperSide::Sell:PaperSide::Buy;
            adopted.paper.state=PaperState::Open;
            adopted.paper.price_ticks=order.price_atoms/grid_.tick_atoms;
            adopted.paper.quantity_steps=quantity_steps(order.quantity_atoms,grid_);
            adopted.paper.filled_steps=quantity_steps(order.executed_atoms,grid_);
            adopted.paper.reduce_only=true;adopted.paper.submit_ns=steady_ns();
            adopted.may_take=order.time_in_force=="GTC";
            active_[long_position?1:0]=std::move(adopted);
            adopted_client_id_=order.client_id;
        }
    }
    for(auto& a:active_){
        if(!a||a->client_id.empty())continue;
        const auto it=std::find_if(account_.orders.begin(),account_.orders.end(),[&](const auto& o){
            return o.client_id==a->client_id;
        });
        if(it==account_.orders.end()){
            a.reset(); // Account positions are refreshed in the same snapshot.
        }else{
            a->paper.filled_steps=quantity_steps(it->executed_atoms,grid_);
            a->paper.state=PaperState::Open;
        }
    }
}
void LiveTrader::apply_private_events(){
    std::deque<PrivateEvent> pending;
    {std::lock_guard lock(mutex_);pending.swap(events_);}
    if(pending.empty())return;
    for(const auto& event:pending){
        if(event.kind==PrivateEventKind::Other)
            throw std::runtime_error("unsupported private event: "+event.event_type);
        if(event.kind==PrivateEventKind::Account && event.account_reason!="ORDER" &&
           event.account_reason!="FUNDING_FEE")
            throw std::runtime_error("external account cashflow or configuration change");
        if(event.kind==PrivateEventKind::Order||event.kind==PrivateEventKind::TradeLite){
            if(event.order.symbol!=symbol_){
                if(std::find(limits_.symbols.begin(),limits_.symbols.end(),event.order.symbol)==limits_.symbols.end()||
                   event.order.client_id.rfind("bem",0)!=0)
                    throw std::runtime_error("external private order event");
                income_dirty_=true;
                continue;
            }
            if(event.order.client_id.rfind(run_prefix_+"_",0)!=0&&
               event.order.client_id!=adopted_client_id_)
                throw std::runtime_error("external private order event");
        }
        if(event.kind==PrivateEventKind::Account||event.kind==PrivateEventKind::Order||
           event.kind==PrivateEventKind::TradeLite){
            income_dirty_=true;
            std::lock_guard lock(mutex_);
            snapshot_known_=false;
            if(event.kind==PrivateEventKind::Order){
                for(auto& a:active_){
                    if(!a||a->client_id!=event.order.client_id)continue;
                    a->paper.filled_steps=quantity_steps(event.order.executed_atoms,grid_);
                    if(terminal(event.order.status))a.reset();
                    break;
                }
            }
        }
    }
}
void LiveTrader::on_market(const MarketEngine& market,std::int64_t mono_ns){
    std::array<std::optional<PaperOrder>,2> copies;
    std::int64_t position_atoms=0,entry_atoms=0;
    bool existing_may_take=false;
    {
        std::lock_guard lock(mutex_);
        last_market_ns_.store(mono_ns,std::memory_order_release);
        const auto health=market.health(mono_ns);
        market_ready_=health.state==RunState::Ready;
        if(!snapshot_known_)return;
        for(std::size_t i=0;i<2;++i)if(active_[i])copies[i]=active_[i]->paper;
        for(const auto& p:account_.positions)if(p.symbol==symbol_){
            position_atoms=p.quantity_atoms;entry_atoms=p.entry_atoms;break;
        }
        existing_may_take=(position_atoms>0&&active_[1]&&active_[1]->may_take)||
                          (position_atoms<0&&active_[0]&&active_[0]->may_take);
        if(position_atoms==0&&pending_place_&&!copies[0]&&!copies[1])return;
    }
    const auto health=market.health(mono_ns);
    const auto steps=quantity_steps(position_atoms,grid_);
    const auto existing_exit_fee=existing_may_take
        ?taker_fee_atoms_.load(std::memory_order_acquire)
        :maker_fee_atoms_.load(std::memory_order_acquire);
    StrategyContext context{market,health,mono_ns,steps,
        {copies[0]?&*copies[0]:nullptr,copies[1]?&*copies[1]:nullptr},
        static_cast<double>(entry_atoms)/static_cast<double>(grid_.tick_atoms),
        entry_atoms,maker_fee_atoms_.load(std::memory_order_acquire),existing_exit_fee};
    std::vector<OrderIntent> intents;
    strategy_.on_market(context,intents);
    bool wake=false;
    {
    std::lock_guard lock(mutex_);
    for(const auto& intent:intents){
        if(rotation_requested_&&intent.action==OrderIntent::Action::Place&&!intent.reduce_only)
            continue;
        if(actions_.size()>=32){fault_=true;if(fault_reason_.empty())fault_reason_="strategy action queue overflow";wake=true;break;}
        if(intent.action==OrderIntent::Action::Place){
            if(pending_place_)continue;
            pending_place_=true;
        }else if(intent.action==OrderIntent::Action::Cancel){
            if(std::any_of(actions_.begin(),actions_.end(),[&](const auto& a){
                return a.action==OrderIntent::Action::Cancel&&a.order_id==intent.order_id;
            }))continue;
        }else if(std::any_of(actions_.begin(),actions_.end(),[](const auto& a){
            return a.action==OrderIntent::Action::Flatten;
        }))continue;
        actions_.push_back({intent.action,intent.side,intent.price_ticks,intent.qty_steps,
                            intent.order_id,intent.reduce_only,std::string(intent.reason)});
        wake=true;
    }
    }
    if(wake)work_ready_.notify_one();
}
LiveAccountView LiveTrader::risk_view() const{
    LiveAccountView view;
    view.reconciled=snapshot_known_&&account_.can_trade;
    view.fresh=snapshot_known_&&Clock::now()-last_refresh_<std::chrono::seconds(2);
    view.private_stream_healthy=private_connected_&&!private_failed_;
    view.one_way=account_.one_way;view.usdt_settled=account_.single_asset;
    view.isolated=true;view.leverage=leverage_;
    view.actual_fees_known=fees_known_;
    {std::lock_guard lock(mutex_);
        view.market_ready=market_ready_&&steady_ns()-last_market_ns_.load(std::memory_order_acquire)<2'000'000'000LL;
    }
    view.loss_baseline_known=ledger_->known_day();
    view.unknown_orders=ledger_->unknown_orders();
    view.hard_stop_latched=ledger_->hard_stop();view.cumulative_stop_latched=ledger_->cumulative_stop();
    view.daily_loss_atoms=ledger_->daily_pnl_atoms()<0?absolute(ledger_->daily_pnl_atoms()):0;
    view.cumulative_loss_atoms=ledger_->cumulative_pnl_atoms()<0?absolute(ledger_->cumulative_pnl_atoms()):0;
    for(const auto& p:account_.positions){
        if(std::find(limits_.symbols.begin(),limits_.symbols.end(),p.symbol)==limits_.symbols.end())
            view.reconciled=false;
        if(!p.isolated)view.isolated=false;
        const auto n=absolute(p.notional_atoms);
        view.account_worst_notional_atoms=add_checked(view.account_worst_notional_atoms,n);
        if(p.symbol==symbol_){
            view.position_qty_atoms=p.quantity_atoms;
            view.symbol_worst_notional_atoms=add_checked(view.symbol_worst_notional_atoms,n);
        }
    }
    for(const auto& o:account_.orders){
        const auto n=ceil_notional(o.price_atoms,o.quantity_atoms-o.executed_atoms);
        view.account_worst_notional_atoms=add_checked(view.account_worst_notional_atoms,n);
        if(o.symbol==symbol_)view.symbol_worst_notional_atoms=add_checked(view.symbol_worst_notional_atoms,n);
        else if(std::find(limits_.symbols.begin(),limits_.symbols.end(),o.symbol)==limits_.symbols.end()||
                o.client_id.rfind("bem",0)!=0)view.reconciled=false;
    }
    const auto reserve=20*kAtomScale;
    if(account_.available_atoms>reserve){
        const auto affordable=ceil_notional(account_.available_atoms-reserve,leverage_*kAtomScale);
        view.affordable_additional_notional_atoms=std::min(affordable,limits_.max_account_atoms);
    }
    return view;
}
void LiveTrader::check_limits(){
    const auto day=utc_ms()/86'400'000;
    if(day!=ledger_->utc_day())throw std::runtime_error("UTC loss day rolled over; restart required");
    const auto wallet_delta=account_.wallet_atoms-wallet_at_start_;
    auto daily=add_checked(daily_income_at_start_,wallet_delta);
    daily=std::min(daily,last_confirmed_income_);
    daily=add_checked(daily,account_.unrealized_atoms);
    ledger_->observe(day,daily,add_checked(prior_cumulative_,daily));
    if(ledger_->hard_stop()||ledger_->cumulative_stop()){
        std::vector<Action> opening;
        {std::lock_guard lock(mutex_);
            for(const auto& a:active_)if(a&&!a->paper.reduce_only)
                opening.push_back({OrderIntent::Action::Cancel,a->paper.side,0,0,a->paper.id,false,"loss_hard_stop"});
        }
        for(const auto& action:opening)cancel(action);
        // Continue watching a carried position and its profitable reduce-only
        // exit; stop the process once the account becomes flat.
        if(account_.positions.empty())set_fault("loss hard stop latched");
    }else if(ledger_->stop_new()){
        std::vector<Action> opening;
        {std::lock_guard lock(mutex_);
            for(const auto& a:active_)if(a&&!a->paper.reduce_only)
                opening.push_back({OrderIntent::Action::Cancel,a->paper.side,0,0,a->paper.id,false,"loss_stop_new"});
        }
        for(const auto& action:opening)cancel(action);
    }
}
std::string LiveTrader::next_client_id(){return run_prefix_+"_"+std::to_string(next_order_++);}
void LiveTrader::place(const Action& action){
    {std::lock_guard lock(mutex_);pending_place_=false;
        if(active_[0]||active_[1])return; // At most one outstanding order during the first live stage.
    }
    if(rotation_requested_&&!action.reduce_only)return;
    const auto price=grid_.price_atoms(action.price_ticks);
    const auto qty=grid_.qty_atoms(action.qty_steps);
    LiveOrderProposal proposal{symbol_,action.side==PaperSide::Buy,action.reduce_only,false,
                               LiveExitReason::None,price,qty};
    const auto decision=check_live_order(limits_,risk_view(),proposal);
    if(!decision.allow)return;
    if(!proposal.reduce_only){
        auto& recent=recent_open_orders_[proposal.buy?0:1];
        const auto now=Clock::now();
        while(!recent.empty()&&now-recent.front()>=std::chrono::minutes(1))recent.pop_front();
        if(recent.size()>=strategy_.config().max_new_orders_per_minute_per_side)return;
    }
    const auto client=next_client_id();
    ledger_->begin_order(client);
    const BinanceOrder request{symbol_,client,proposal.buy,proposal.reduce_only,true,
                               format_atoms(qty),format_atoms(price)};
    const auto response=rest_.new_order(request);
    if(response.status!=200){
        const auto code=binance_error_code(response);
        // The exchange explicitly rejected a post-only order that would take
        // liquidity. No order exists, so the durable send intent can be cleared.
        if(response.status==400&&code==-5022){ledger_->resolve_order(client);return;}
        throw std::runtime_error("new order response unresolved HTTP "+std::to_string(response.status)+
            (code?" code="+std::to_string(*code):" code=unavailable"));
    }
    if(json_string(json_member(response.body,"clientOrderId"))!=client)
        throw std::runtime_error("new order acknowledgement identity mismatch");
    ledger_->resolve_order(client);
    if(!proposal.reduce_only)recent_open_orders_[proposal.buy?0:1].push_back(Clock::now());
    Active active;
    active.client_id=client;active.paper.id=next_order_-1;
    active.paper.side=action.side;active.paper.state=PaperState::Open;
    active.paper.price_ticks=action.price_ticks;active.paper.quantity_steps=action.qty_steps;
    active.paper.reduce_only=action.reduce_only;active.paper.submit_ns=steady_ns();
    {std::lock_guard lock(mutex_);active_[action.side==PaperSide::Buy?0:1]=std::move(active);}
    ++orders_sent_;
    refresh();
}
void LiveTrader::cancel(const Action& action){
    std::string client;
    {
        std::lock_guard lock(mutex_);
        auto& a=active_[action.side==PaperSide::Buy?0:1];
        if(!a||a->paper.id!=action.order_id||a->client_id.empty())return;
        client=a->client_id;a->paper.state=PaperState::CancelPending;
    }
    const auto response=rest_.cancel_order(symbol_,client);
    if(response.status!=200){
        if(response.status!=400&&response.status!=404)
            throw std::runtime_error("cancel outcome ambiguous HTTP "+std::to_string(response.status));
        HttpResponse query_response;
        for(int poll=0;poll<10;++poll){
            query_response=rest_.find_order(symbol_,client);
            if(query_response.status!=400&&query_response.status!=404)break;
            if(poll<9)std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        const auto query=checked_body(query_response,"reconcile cancel race");
        if(!terminal(json_string(json_member(query,"status"))))
            throw std::runtime_error("cancel outcome ambiguous");
    }
    refresh();
}
void LiveTrader::cancel_all() noexcept{
    try{
        const auto response=rest_.cancel_all(symbol_);
        if(response.status!=200){set_fault("cancel all HTTP "+std::to_string(response.status));return;}
        refresh();
    }catch(const std::exception& e){set_fault(std::string("cancel all outcome unknown: ")+e.what());}
}
void LiveTrader::preserve_profit_exit() noexcept{
    try{
        last_exit_reprice_=Clock::now();
        refresh(true);
        // Stop exposure growth, including an opening order that filled during shutdown.
        for(int attempt=0;attempt<3;++attempt){
            std::vector<Action> opening;
            {std::lock_guard lock(mutex_);
                for(const auto& a:active_)if(a&&!a->paper.reduce_only)
                    opening.push_back({OrderIntent::Action::Cancel,a->paper.side,0,0,a->paper.id,false,"shutdown"});
            }
            if(opening.empty())break;
            for(const auto& action:opening)cancel(action);
            refresh(true);
        }
        if(std::any_of(account_.orders.begin(),account_.orders.end(),[&](const auto& o){
            return o.symbol==symbol_&&!o.reduce_only;
        }))
            throw std::runtime_error("opening order remains at shutdown");
        auto position=std::find_if(account_.positions.begin(),account_.positions.end(),[&](const auto& p){
            return p.symbol==symbol_&&p.quantity_atoms!=0;
        });
        if(position==account_.positions.end()){
            if(std::any_of(account_.orders.begin(),account_.orders.end(),
                [&](const auto& o){return o.symbol==symbol_;}))cancel_all();
            return;
        }
        bool long_position=position->quantity_atoms>0;
        auto entry_atoms=position->entry_atoms;
        auto qty=absolute(position->quantity_atoms);
        const auto maker=maker_fee_atoms_.load(std::memory_order_acquire);
        if(maker<0)throw std::runtime_error("maker exit fee rate unknown");
        for(const auto& order:account_.orders){
            if(order.symbol!=symbol_||!order.reduce_only)continue;
            if(order.side!=(long_position?"SELL":"BUY"))
                throw std::runtime_error("existing exit does not match position");
            const auto target=net_profit_exit_ticks(entry_atoms,grid_.tick_atoms,
                maker,maker,strategy_.config().min_net_exit_bps,long_position);
            const bool profitable=long_position?order.price_atoms>=grid_.price_atoms(target)
                                               :order.price_atoms<=grid_.price_atoms(target);
            const auto ticker=checked_body(rest_.book_ticker(symbol_),"maker exit book ticker");
            const auto bid=atoms_field(ticker,"bidPrice");
            const auto ask=atoms_field(ticker,"askPrice");
            if(bid<=0||ask<=bid)throw std::runtime_error("invalid maker exit book ticker");
            const auto desired=long_position?std::max(target,bid/grid_.tick_atoms+1)
                                            :std::min(target,(ask-1)/grid_.tick_atoms);
            const bool close_to_target=long_position
                ?order.price_atoms<=grid_.price_atoms(desired)
                :order.price_atoms>=grid_.price_atoms(desired);
            if(profitable&&order.quantity_atoms-order.executed_atoms==qty&&
               order.time_in_force=="GTX"&&close_to_target)return;
            const auto client_id=order.client_id;
            const auto response=rest_.cancel_order(symbol_,client_id);
            if(response.status!=200)throw std::runtime_error("obsolete exit cancel unresolved");
            refresh(true);
            break;
        }
        position=std::find_if(account_.positions.begin(),account_.positions.end(),[&](const auto& p){
            return p.symbol==symbol_&&p.quantity_atoms!=0;
        });
        if(position==account_.positions.end()){
            if(std::any_of(account_.orders.begin(),account_.orders.end(),
                [&](const auto& o){return o.symbol==symbol_;}))cancel_all();
            return;
        }
        long_position=position->quantity_atoms>0;
        entry_atoms=position->entry_atoms;
        qty=absolute(position->quantity_atoms);
        for(int attempt=0;attempt<5;++attempt){
            position=std::find_if(account_.positions.begin(),account_.positions.end(),[&](const auto& p){
                return p.symbol==symbol_&&p.quantity_atoms!=0;
            });
            if(position==account_.positions.end())return;
            long_position=position->quantity_atoms>0;
            entry_atoms=position->entry_atoms;
            qty=absolute(position->quantity_atoms);
            const auto current_maker=maker_fee_atoms_.load(std::memory_order_acquire);
            const auto target=net_profit_exit_ticks(entry_atoms,grid_.tick_atoms,
                current_maker,current_maker,strategy_.config().min_net_exit_bps,long_position);
            const auto ticker=checked_body(rest_.book_ticker(symbol_),"maker exit book ticker");
            const auto bid=atoms_field(ticker,"bidPrice");
            const auto ask=atoms_field(ticker,"askPrice");
            if(bid<=0||ask<=bid)throw std::runtime_error("invalid maker exit book ticker");
            // A GTX sell must be above the bid; a GTX buy must be below the ask.
            const auto quote=long_position
                ?std::max(target,bid/grid_.tick_atoms+1)
                :std::min(target,(ask-1)/grid_.tick_atoms);
            if(quote<=0)throw std::runtime_error("maker exit price outside grid");
            const auto client=next_client_id();
            ledger_->begin_order(client);
            const BinanceOrder request{symbol_,client,!long_position,true,true,
                                       format_atoms(qty),format_atoms(grid_.price_atoms(quote))};
            const auto response=rest_.new_order(request);
            if(response.status==400&&binance_error_code(response)==-5022){
                ledger_->resolve_order(client);
                refresh(true);
                if(std::none_of(account_.positions.begin(),account_.positions.end(),
                    [&](const auto& p){return p.symbol==symbol_;}))return;
                continue;
            }
            if(response.status!=200||json_string(json_member(response.body,"clientOrderId"))!=client)
                throw std::runtime_error("maker profit exit outcome unresolved");
            ledger_->resolve_order(client);
            Active active;
            active.client_id=client;active.paper.id=next_order_-1;
            active.paper.side=long_position?PaperSide::Sell:PaperSide::Buy;
            active.paper.state=PaperState::Open;
            active.paper.price_ticks=quote;
            active.paper.quantity_steps=quantity_steps(qty,grid_);
            active.paper.reduce_only=true;active.paper.submit_ns=steady_ns();
            {std::lock_guard lock(mutex_);active_[long_position?1:0]=std::move(active);}
            ++orders_sent_;
            refresh(true);
            return;
        }
        throw std::runtime_error("maker profit exit repeatedly crossed the book");
    }catch(const std::exception& e){set_fault(std::string("profit exit preservation failed: ")+e.what());}
}
void LiveTrader::pump(){
    if(fault_)return;
    try{
        if(private_failed_||!private_connected_)throw std::runtime_error("private stream disconnected");
        if(Clock::now()-last_keepalive_>std::chrono::minutes(30)){
            (void)checked_body(rest_.keepalive_listen_key(),"listen key keepalive");
            last_keepalive_=Clock::now();
        }
        if(Clock::now()-last_deadman_>std::chrono::seconds(10)){
            (void)checked_body(rest_.countdown_cancel_all(symbol_,30'000),"dead-man cancel timer");
            last_deadman_=Clock::now();
        }
        apply_private_events();
        const auto multi=multi_session_;
        const auto normal_due=multi?std::chrono::seconds(10):std::chrono::seconds(1);
        const auto full_due=multi?std::chrono::seconds(60):std::chrono::seconds(10);
        if(!snapshot_known_||Clock::now()-last_refresh_>normal_due||
           Clock::now()-last_full_refresh_>full_due)
            refresh(Clock::now()-last_full_refresh_>full_due);
        if(income_dirty_||Clock::now()-last_income_>
            (multi?std::chrono::seconds(30):std::chrono::seconds(10)))refresh_income();
        check_limits();
        if(fault_)return;
        if(rotation_requested_){
            for(const auto& a:active_)if(a&&!a->paper.reduce_only){
                cancel({OrderIntent::Action::Cancel,a->paper.side,0,0,a->paper.id,false,"symbol_rotation"});
                break;
            }
        }
        // A private fill can arrive before the next usable market callback.
        // Arm the exit from the account snapshot, including on a stale feed.
        const auto position=std::find_if(account_.positions.begin(),account_.positions.end(),
            [&](const auto& p){return p.symbol==symbol_&&p.quantity_atoms!=0;});
        if(position!=account_.positions.end()){
            const auto quantity=absolute(position->quantity_atoms);
            const auto long_position=position->quantity_atoms>0;
            const auto side=long_position?"SELL":"BUY";
            const auto maker=maker_fee_atoms_.load(std::memory_order_acquire);
            const auto covered=std::any_of(account_.orders.begin(),account_.orders.end(),
                [&](const auto& order){
                    if(order.symbol!=symbol_||!order.reduce_only||order.side!=side||
                       order.quantity_atoms-order.executed_atoms!=quantity||
                       order.time_in_force!="GTX")return false;
                    const auto target=net_profit_exit_ticks(position->entry_atoms,
                        grid_.tick_atoms,maker,maker,strategy_.config().min_net_exit_bps,long_position);
                    return long_position?order.price_atoms>=grid_.price_atoms(target)
                                        :order.price_atoms<=grid_.price_atoms(target);
                });
            if(!covered||Clock::now()-last_exit_reprice_>std::chrono::seconds(30)){
                preserve_profit_exit();if(fault_)return;
            }
        }
        if(steady_ns()-last_market_ns_.load(std::memory_order_acquire)>2'000'000'000LL &&
           Clock::now()-started_at_>std::chrono::seconds(30)){
            throw std::runtime_error("market feed stale");
        }
        Action action;
        bool has_action=false;
        {std::lock_guard lock(mutex_);
            if(!actions_.empty()){action=std::move(actions_.front());actions_.pop_front();has_action=true;}
        }
        if(!has_action)return;
        if(action.action==OrderIntent::Action::Place){
            if(!action.reduce_only&&order_budget_){
                auto& attempts=order_budget_->opening_attempts[symbol_];
                const auto now=Clock::now();
                while(!attempts.empty()&&now-attempts.front()>=std::chrono::minutes(1))
                    attempts.pop_front();
                if(attempts.size()>=2){
                    std::lock_guard lock(mutex_);pending_place_=false;
                    return;
                }
                attempts.push_back(now);
            }
            refresh(true);check_limits();if(!fault_)place(action);
        }else if(action.action==OrderIntent::Action::Cancel)cancel(action);
        else throw std::runtime_error("strategy requested a forbidden market exit");
    }catch(const std::exception& e){set_fault(e.what());}
}
void LiveTrader::shutdown() noexcept{
    if(stopped_)return;stopped_=true;
    if(owns_orders_){
        preserve_profit_exit();
        try{
            (void)checked_body(rest_.countdown_cancel_all(symbol_,0),"disable dead-man timer");
        }catch(...){set_fault("dead-man timer remains armed");}
    }
    private_thread_.request_stop();
    if(private_thread_.joinable())private_thread_.join();
}
} // namespace bem
