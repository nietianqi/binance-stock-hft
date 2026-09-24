#pragma once
#include "bem/engine.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bem {
enum class PaperSide { Buy, Sell };
enum class PaperState { PendingAck, Open, CancelPending, Filled, Canceled, Rejected };
// L2 cannot show our queue position, so fills are reported as two estimates (design §8).
// Both fill on trades printed beyond the order price. The conservative model never
// treats displayed cancellations as queue progress. The optimistic model may.
struct QueueModel {
    std::int64_t queue_multiplier_permille{2000}; // initial queue estimate from displayed quantity
    bool consume_normal_qty{true};                // deplete the queue with nq instead of q
    bool advance_on_book_shrink{false};           // cancellations may be behind us
    bool fill_on_book_cross{false};               // counterfactual crossing quote fill
};
inline constexpr QueueModel kConservativeQueue{2000,true,false,false};
inline constexpr QueueModel kOptimisticQueue{1000,false,true,true};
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
    std::int64_t queue_ahead_steps{0};
    std::int64_t cross_credited_steps{0};
    std::int64_t submit_ns{0}, ack_due_ns{0}, cancel_due_ns{0};
    bool acknowledged{false};
    bool ack_book_unknown{false}; // no synced book at ACK: exchange outcome unknown, kept live
    bool trade_through{false};    // filled by trades printed beyond our price
    bool book_cross{false};       // filled by opposite quotes reaching our price
    std::string reject_reason;
};

// Paper-only exchange simulator for post-only LIMIT orders. It applies exchange rules
// and never rejects for local data health; the caller's risk policy cancels instead.
// One order per side avoids treating the same public trade volume as two fills.
class PaperBroker {
public:
    explicit PaperBroker(PaperLimits limits);
    std::uint64_t submit(PaperSide side, std::int64_t price_ticks,
                         std::int64_t quantity_steps, const MarketEngine& market,
                         std::int64_t now_ns);
    bool cancel(std::uint64_t id, std::int64_t now_ns);
    // Requests a cancel for every exposed order without one in flight.
    std::size_t cancel_all(std::int64_t now_ns);
    void advance(std::int64_t now_ns, const MarketEngine& market);
    // After each book change: optionally advances queue and credits hypothetical crossings.
    void on_book(const MarketEngine& market, std::int64_t now_ns);
    void on_trade(const AggTrade& trade, const MarketEngine& market);
    [[nodiscard]] const std::vector<PaperOrder>& orders() const noexcept { return orders_; }
    [[nodiscard]] std::int64_t position_steps() const noexcept { return position_steps_; }
    [[nodiscard]] std::int64_t total_fill_steps() const noexcept { return total_fill_steps_; }
private:
    [[nodiscard]] bool exposed(const PaperOrder& order) const noexcept;
    [[nodiscard]] bool live(const PaperOrder& order) const noexcept;
    [[nodiscard]] bool crosses(PaperSide side, std::int64_t price_ticks,
                               const OrderBook& book) const noexcept;
    [[nodiscard]] std::int64_t queue_cap(const PaperOrder& order, const OrderBook& book) const;
    void fill(PaperOrder& order, std::int64_t steps);
    PaperLimits limits_;
    std::vector<PaperOrder> orders_;
    std::uint64_t next_id_{1};
    std::uint64_t last_trade_id_{0};
    std::int64_t position_steps_{0}, total_fill_steps_{0};
};
std::string_view paper_state_name(PaperState state) noexcept;
} // namespace bem
