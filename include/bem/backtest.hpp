#pragma once
#include "bem/market_hours.hpp"
#include "bem/player.hpp"
#include "bem/strategy.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace bem {
inline constexpr std::array<std::int64_t,4> kMarkoutHorizonsNs{100'000'000,500'000'000,1'000'000'000,5'000'000'000};
inline constexpr std::array<std::string_view,4> kMarkoutNames{"100ms","500ms","1s","5s"};
inline constexpr std::array<std::size_t,2> kMidMoveHorizons{1,5};
inline constexpr std::array<std::string_view,4> kFillModels{
    "conservative","optimistic_no_cross","optimistic","stress"};
inline constexpr std::array<QueueModel,4> kFillModelQueues{
    kConservativeQueue,{1000,false,true,false},kOptimisticQueue,kStressQueue};
inline constexpr std::array<std::string_view,8> kStudySignals{"microprice_bps","obi_l1","ofi_100ms","ofi_250ms",
                                                              "ofi_500ms","ofi_1s","trade_imb_250ms","trade_imb_1s"};
struct BacktestConfig {
    TouchQuoterConfig strategy;
    // Decimal quantities resolved on each recording's grid; when set they replace
    // strategy.qty_steps and strategy.max_abs_position_steps. qty alone also limits the
    // position to one clip.
    std::string qty,max_position;
    std::int64_t ack_latency_ns{20'000'000},cancel_latency_ns{20'000'000};
    double fee_bps{0.0};                   // per fill, bps of notional; negative for a rebate
    double taker_fee_bps{0.0};             // emergency exits; supply the actual account fee
    std::int64_t study_grid_ns{100'000'000}; // signal study sampling interval; 0 disables it
    RecordingPlayer::Adjust adjust_engine; // override the recorded engine budgets
};
// Markouts are in ticks per unit, positive when the top-of-book mid moved in our favour:
// mid at fill time + horizon minus the fill price for a buy, the reverse for a sell. Fill
// and mid times are on the exchange timeline (local clock). NaN when the recording ends
// first or the book is unknown at that time (an invalid interval or reconnect).
struct FillStats {
    std::array<std::uint64_t,4> fills{};  // by FillType
    std::array<std::int64_t,4> qty{};
    // Quantity-weighted markout sums and the quantity that had one, by FillType x horizon.
    std::array<std::array<double,4>,4> markout_sum{};
    std::array<std::array<std::int64_t,4>,4> markout_qty{};
    std::array<double,4> marked_fee_ticks{};
    double notional_ticks{0},fee_ticks{0}; // price ticks x quantity steps
    void add(const PaperFill& fill,const std::array<double,4>& markout_ticks,double fee_ticks) noexcept;
    [[nodiscard]] std::uint64_t total_fills() const noexcept;
    [[nodiscard]] std::int64_t total_qty() const noexcept;
    [[nodiscard]] double average_markout(std::size_t type,std::size_t horizon) const noexcept;
    [[nodiscard]] double average_markout(std::size_t horizon) const noexcept; // all fill types
    [[nodiscard]] double average_price() const noexcept;                        // ticks
    [[nodiscard]] double average_fee() const noexcept;                          // ticks per unit
    [[nodiscard]] double marked_edge_ticks(std::size_t horizon) const noexcept;
};
struct ModelSummary {
    std::string_view model;
    std::uint64_t orders{0},filled_orders{0},canceled{0},rejected{0};
    FillStats all;
    std::map<std::string_view,FillStats> sessions;            // by us_equity_session of the fill
    double pnl_ticks{0};                   // fills marked at each recording's last mid, before fees
    double realized_pnl_ticks{0},unrealized_pnl_ticks{0};
    double liquidation_cost_ticks{0},terminal_taker_fee_ticks{0};
    std::uint64_t open_exposure_recordings{0};
    std::map<std::string_view,std::uint64_t> cancel_requests; // by strategy reason
    std::map<std::string,std::uint64_t> submit_refusals;      // intents the broker refused, by reason
};
// Pearson correlation and sign-bucket means of a signal against the later mid change.
struct SignalStats {
    std::uint64_t n{0};
    double mean_x{0},mean_y{0},m2x{0},m2y{0},cxy{0};
    std::array<std::uint64_t,3> bucket_n{}; // signal < 0, == 0, > 0
    std::array<double,3> bucket_sum{};      // mid change in ticks
    void add(double x,double y) noexcept;
    [[nodiscard]] double ic() const noexcept;
    [[nodiscard]] double bucket_mean(std::size_t bucket) const noexcept;
};
// Signals sampled at most every grid_ns while health is READY, against the top-of-book
// mid change over each markout horizon. Both are on the receive timeline: what a strategy
// knew at the sample and what it saw later.
struct SignalStudy {
    std::int64_t grid_ns{0};
    std::uint64_t samples{0};
    std::array<std::array<SignalStats,4>,8> stats{}; // kStudySignals x kMarkoutHorizonsNs
};
struct BacktestFill {
    std::string_view model,session;
    std::size_t recording{0};
    PaperFill fill;
    std::array<double,4> markout_ticks{};
    std::array<double,2> mid_move_markout_ticks{};
    double fee_ticks{0};
    bool comparable{true}; // false when the recording crossed an unknown-data interval
};
struct BacktestOrder {
    std::string_view model,session;  // session of the submit time
    std::size_t recording{0};
    PaperOrder order;
    std::string_view cancel_reason;  // the strategy's reason for its cancel request, if any
    bool comparable{true};
};
struct BacktestRecording {
    std::string path;
    PlayerSummary summary;
    Grid grid;
    std::uint64_t events{0},bbo_mismatches{0},flow_overflows{0};
    std::int64_t first_event_ns{0},last_event_ns{0};
    bool exposure_unknown{false};
    std::array<std::uint64_t,4> late_fills_by_model{};
    std::array<bool,4> model_comparable{true,true,true,true};
    std::array<std::int64_t,4> ending_position_steps{};
    // Complete, with no invalid interval and no BBO mismatch.
    [[nodiscard]] bool clean() const noexcept;
};
struct BacktestReport {
    std::vector<BacktestRecording> recordings;
    std::array<ModelSummary,4> models;     // kFillModels order
    SignalStudy study;
    std::vector<BacktestOrder> orders;
    std::vector<BacktestFill> fills;
    // 0 every recording clean; 3 usable with caveats; 2 no recording ever synchronized.
    [[nodiscard]] int exit_code() const noexcept;
};
// Drives one TouchQuoter per fill model over each recording through the paper broker
// (orders and inventory never cross files), measures what the fills were worth and
// studies the signals the strategy can gate on.
BacktestReport run_backtest(const std::vector<std::string>& recordings,const std::string& symbol,
                            const BacktestConfig& config);
// Writes <prefix>_orders.csv (one row per order with its fills aggregated) and
// <prefix>_fills.csv.
void write_backtest_csv(const BacktestReport& report,const std::string& prefix);
} // namespace bem
