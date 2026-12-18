#pragma once
#include "bem/binance_rest.hpp"
#include "bem/binance_state.hpp"
#include "bem/live_ledger.hpp"
#include "bem/strategy.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace bem {
struct LiveIncomeCache {
    std::int64_t day_start_ms{-1},daily_income_atoms{0};
    std::chrono::steady_clock::time_point updated_at{};
};
struct LiveOrderBudget {
    std::unordered_map<std::string,std::deque<std::chrono::steady_clock::time_point>> opening_attempts;
};
class LiveTrader {
public:
    using PrivateTransport=std::function<void(std::string_view,std::string_view,std::stop_token,
        const std::function<void(std::string_view)>&,const WebSocketOptions&,WebSocketStats*)>;
    LiveTrader(BinanceRest rest,LiveRiskLimits limits,std::string symbol,Grid grid,
               TouchQuoterConfig strategy_config,std::string state_path,
               PrivateTransport private_transport=websocket_read,
               std::shared_ptr<LiveLedger> shared_ledger={},bool multi_session=false,
               std::shared_ptr<LiveIncomeCache> income_cache={},
               std::shared_ptr<LiveOrderBudget> order_budget={});
    LiveTrader(const LiveTrader&)=delete;
    LiveTrader& operator=(const LiveTrader&)=delete;
    ~LiveTrader();
    void start();
    void on_market(const MarketEngine& market,std::int64_t mono_ns);
    void request_rotation() noexcept {rotation_requested_=true;}
    void pump();
    bool wait_for_work(std::chrono::milliseconds timeout);
    void shutdown() noexcept;
    [[nodiscard]] bool faulted() const noexcept {return fault_.load();}
    [[nodiscard]] bool flat_for_rotation() const;
    [[nodiscard]] std::string fault_reason() const;
    [[nodiscard]] std::uint64_t orders_sent() const noexcept {return orders_sent_;}
private:
    struct Active {PaperOrder paper;std::string client_id;bool may_take{false};};
    struct Action {
        OrderIntent::Action action{};
        PaperSide side{};
        std::int64_t price_ticks{0},qty_steps{0};
        std::uint64_t order_id{0};
        bool reduce_only{false};
        std::string reason;
    };
    void set_fault(std::string reason);
    void refresh(bool all_orders=false);
    void refresh_income();
    std::int64_t income_between(std::int64_t start_ms,std::int64_t end_ms);
    void apply_private_events();
    void place(const Action& action);
    void cancel(const Action& action);
    void cancel_all() noexcept;
    void preserve_profit_exit() noexcept;
    void check_limits();
    LiveAccountView risk_view() const;
    std::string next_client_id();
    void reconcile_active();
    static std::int64_t utc_ms();
    BinanceRest rest_;
    PrivateTransport private_transport_;
    LiveRiskLimits limits_;
    std::string symbol_;
    Grid grid_;
    TouchQuoter strategy_;
    std::shared_ptr<LiveLedger> ledger_;
    std::shared_ptr<LiveIncomeCache> income_cache_;
    std::shared_ptr<LiveOrderBudget> order_budget_;
    bool multi_session_{false};
    std::string listen_key_;
    std::jthread private_thread_;
    std::atomic<bool> private_connected_{false},private_failed_{false},fault_{false},rotation_requested_{false};
    mutable std::mutex mutex_;
    std::condition_variable work_ready_;
    std::string fault_reason_;
    std::deque<PrivateEvent> events_;
    std::deque<Action> actions_;
    std::array<std::deque<std::chrono::steady_clock::time_point>,2> recent_open_orders_{};
    std::array<std::optional<Active>,2> active_{};
    bool pending_place_{false},market_ready_{false};
    std::atomic<std::int64_t> last_market_ns_{0};
    std::chrono::steady_clock::time_point started_at_{};
    BinanceAccount account_;
    bool snapshot_known_{false},fees_known_{false},income_dirty_{false};
    std::atomic<std::int64_t> maker_fee_atoms_{-1},taker_fee_atoms_{-1};
    bool config_known_{false};
    std::unordered_set<std::string> verified_isolated_;
    std::string mode_json_;
    std::int64_t leverage_{0},daily_income_at_start_{0},last_confirmed_income_{0};
    std::int64_t wallet_at_start_{0},prior_cumulative_{0};
    std::chrono::steady_clock::time_point last_refresh_{},last_full_refresh_{},last_config_refresh_{},last_income_{},last_keepalive_{},last_deadman_{},last_exit_reprice_{};
    std::uint64_t next_order_{1},orders_sent_{0};
    std::string run_prefix_;
    std::string adopted_client_id_;
    bool startup_recovery_{false};
    bool stopped_{false},owns_orders_{false};
};
} // namespace bem
