#pragma once
#include "bem/book.hpp"
#include <array>
#include <cstdint>
#include <vector>

namespace bem {
inline constexpr std::array<std::size_t,5> kObiDepths{1,3,5,10,20};
// Flow windows by receive time (design §7): 100ms, 250ms, 500ms, 1s. aggTrade is pushed
// about 150ms after the trade (E - T), so trade windows describe information received in
// the window, not trades executed in it.
inline constexpr std::array<std::int64_t,4> kFlowWindowsNs{100'000'000,250'000'000,500'000'000,1'000'000'000};

// L1 fields come from the top of book (bookTicker when it is ahead of L2); OBI deeper than
// one level comes from L2. Each part carries its own update ID and receive time.
struct Features {
    bool valid{false};                 // top of book, mid and microprice are usable
    std::uint64_t top_update_id{0};
    std::int64_t top_receive_ns{0};
    bool top_from_ticker{false};
    std::uint64_t depth_update_id{0}, last_trade_id{0};
    std::int64_t receive_mono_ns{0};   // L2 depth event behind the OBI levels
    std::int64_t last_trade_ns{0};     // receive time of the latest trade; 0 until the first
    std::int64_t spread_ticks{0};
    double spread_bps{0};
    double mid_ticks{0};
    double microprice_ticks{0};
    double microprice_offset_bps{0};   // microprice minus mid
    std::array<double,5> obi{};        // top 1 (top of book), 3, 5, 10, 20 (L2)
    std::array<bool,5> obi_valid{};    // false when a side lacks N levels in the known range
    std::array<double,4> trade_imbalance{};  // signed / total aggressor quantity per window
    std::array<std::int64_t,4> ofi_steps{};  // L1 order-flow imbalance per window
    double trade_imbalance_1s{0};
    bool flow_truncated{false}; // a 1s flow window lost samples from the bounded rings
};

class FeatureEngine {
public:
    void reset() noexcept;
    void on_trade(const AggTrade& trade) noexcept;
    // Every change of the top of book, from depth or bookTicker, feeds L1 OFI.
    void on_top(const TopOfBook& top) noexcept;
    [[nodiscard]] Features compute(const TopOfBook& top, const OrderBook& book, std::int64_t now_ns) const noexcept;
    [[nodiscard]] std::uint64_t flow_overflows() const noexcept { return trades_.overflows+ofi_.overflows; }
private:
    struct Sample { std::int64_t ns; std::int64_t value; };
    // Allocated once at construction; keeps the engine small enough for the stack.
    struct Ring {
        std::vector<Sample> items=std::vector<Sample>(4096);
        std::size_t next{0}, count{0};
        std::uint64_t overflows{0};
        std::int64_t truncated_until_ns{0};
        void push(Sample s) noexcept;
        void clear() noexcept { next=0; count=0; overflows=0; truncated_until_ns=0; }
    };
    Ring trades_, ofi_;
    std::uint64_t last_trade_id_{0};
    std::int64_t last_trade_ns_{0};
    bool have_top_{false};
    TopOfBook last_top_{};
};
} // namespace bem
