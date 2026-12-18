#pragma once
#include "bem/engine.hpp"
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace bem {
enum class PaperSide { Buy, Sell };
enum class PaperState { PendingAck, Open, CancelPending, Filled, Canceled, Rejected };
enum class FillType { Queue, Through, Cross, Taker };
// L2 cannot show our queue position, so fills are simulated under several assumptions
// (design §8). All of them fill on trades printed beyond the order price.
//  conservative: queue 2x displayed, depleted only by nq, cancellations never help.
//  optimistic:   queue 1x displayed, depleted by q, shrinking levels move us up, and
//                opposite quotes crossing our price count as fills.
//  stress:       conservative queue plus crossing fills: the fewest benign fills with
//                every adverse one; the admission baseline.
struct QueueModel {
    std::int64_t queue_multiplier_permille{2000}; // initial queue estimate from displayed quantity
    bool consume_normal_qty{true};                // deplete the queue with nq instead of q
    bool advance_on_book_shrink{false};           // cancellations may be behind us
    bool fill_on_book_cross{false};               // counterfactual crossing quote fill
};
inline constexpr QueueModel kConservativeQueue{2000,true,false,false};
inline constexpr QueueModel kOptimisticQueue{1000,false,true,true};
inline constexpr QueueModel kStressQueue{2000,true,false,true};
struct PaperLimits {
    std::int64_t max_abs_position_steps{0};
    std::int64_t max_order_steps{0};
    std::int64_t ack_latency_ns{0};
    std::int64_t cancel_latency_ns{0};
    std::size_t max_history{10'000};
    QueueModel queue{kConservativeQueue};
};
struct PaperOrder {
    std::uint64_t id{0};
    PaperSide side{PaperSide::Buy};
    PaperState state{PaperState::PendingAck};
    std::int64_t price_ticks{0}, quantity_steps{0}, filled_steps{0};
    std::int64_t queue_ahead_steps{0}, queue_at_submit_steps{0}, queue_at_ack_steps{0};
    std::int64_t displayed_at_submit_steps{0},ofi_250ms_at_submit_steps{0};
    double microprice_bps_at_submit{0},obi_l1_at_submit{0};
    std::int64_t cross_credited_steps{0};
    // arrival_ns: estimated exchange arrival (submit + half the ACK round trip). Market
    // events are compared with it on the exchange timeline when they carry one.
    std::int64_t submit_ns{0}, arrival_ns{0}, ack_due_ns{0}, cancel_due_ns{0};
    bool arrived{false}; // exchange-side GTX check has run; may fill before local ACK
    bool acknowledged{false};
    bool reduce_only{false};
    bool arrival_book_unknown{false};
    bool ack_book_unknown{false}; // no synced book at ACK: exchange outcome unknown, kept live
    bool trade_through{false};    // filled by trades printed beyond our price
    bool book_cross{false};       // filled by opposite quotes reaching our price
    std::string reject_reason;
};
struct PaperFill {
    std::uint64_t order_id{0};
    PaperSide side{PaperSide::Buy};
    FillType type{FillType::Queue};
    // ns: when the fill became known locally; event_ns: when the trade or crossing quote
    // happened on the exchange timeline (local clock), ns when unknown.
    std::int64_t ns{0}, event_ns{0}, price_ticks{0}, qty_steps{0};
};

// Paper-only exchange simulator for post-only LIMIT orders. It applies exchange rules
// and never rejects for local data health; the caller's risk policy cancels instead.
// One order per side avoids treating the same public trade volume as two fills. Prices
// are judged against the engine's top of book, the freshest BBO it has.
class PaperBroker {
public:
    explicit PaperBroker(PaperLimits limits);
    std::uint64_t submit(PaperSide side, std::int64_t price_ticks,
                         std::int64_t quantity_steps, const MarketEngine& market,
                         std::int64_t now_ns, bool reduce_only=false);
    // Paper emergency exit at the opposite best quote. Requires enough displayed size,
    // no in-flight orders and a known, healthy book; never used for opening exposure.
    std::uint64_t flatten(const MarketEngine& market,std::int64_t now_ns);
    bool cancel(std::uint64_t id, std::int64_t now_ns);
    // Requests a cancel for every exposed order without one in flight.
    std::size_t cancel_all(std::int64_t now_ns);
    void advance(std::int64_t now_ns, const MarketEngine& market);
    // After each book or top-of-book change: optionally advances the queue and credits
    // hypothetical crossings. event_ns is the change on the exchange timeline, 0 if unknown.
    void on_book(const MarketEngine& market, std::int64_t now_ns, std::int64_t event_ns = 0);
    void on_trade(const AggTrade& trade, const MarketEngine& market);
    // Every order ever submitted, in id order.
    [[nodiscard]] const std::vector<PaperOrder>& orders() const noexcept { return orders_; }
    // The exposed order on a side, or null; valid until the next submit.
    [[nodiscard]] const PaperOrder* active(PaperSide side) const noexcept;
    [[nodiscard]] const std::vector<PaperFill>& fills() const noexcept { return fills_; }
    [[nodiscard]] const PaperLimits& limits() const noexcept { return limits_; }
    [[nodiscard]] std::int64_t position_steps() const noexcept { return position_steps_; }
    [[nodiscard]] double position_entry_ticks() const noexcept { return position_entry_ticks_; }
    [[nodiscard]] std::int64_t total_fill_steps() const noexcept { return total_fill_steps_; }
    [[nodiscard]] std::uint64_t late_fills() const noexcept { return late_fills_; }
    [[nodiscard]] static bool exposed(const PaperOrder& order) noexcept;
private:
    [[nodiscard]] bool live(const PaperOrder& order) const noexcept;
    [[nodiscard]] std::int64_t queue_cap(const PaperOrder& order, const MarketEngine& market) const;
    void fill(PaperOrder& order, std::int64_t steps, std::int64_t now_ns, std::int64_t event_ns, FillType type);
    void prune() noexcept; // drops orders that left the exposed states from exposed_
    PaperLimits limits_;
    std::vector<PaperOrder> orders_;
    // Indices of exposed orders, oldest first; at most one per side, so per-event work
    // does not grow with the order history.
    std::vector<std::size_t> exposed_;
    std::multimap<std::int64_t,std::size_t> canceled_by_due_; // for late exchange-time prints
    std::vector<PaperFill> fills_;
    std::uint64_t next_id_{1};
    std::uint64_t last_trade_id_{0};
    std::int64_t position_steps_{0}, total_fill_steps_{0};
    double position_entry_ticks_{0};
    std::uint64_t late_fills_{0};
};
std::string_view paper_state_name(PaperState state) noexcept;
std::string_view fill_type_name(FillType type) noexcept;
// Best price of the freshest top of book on the order's side; 0 when unknown.
std::int64_t best_price(PaperSide side, const MarketEngine& market) noexcept;
} // namespace bem
