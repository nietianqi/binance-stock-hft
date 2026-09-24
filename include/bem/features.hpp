#pragma once
#include "bem/book.hpp"
#include <array>
#include <cstdint>
#include <vector>

namespace bem {
inline constexpr std::array<std::size_t,5> kObiDepths{1,3,5,10,20};
// Flow windows by receive time (design §7): 100ms, 250ms, 500ms, 1s.
inline constexpr std::array<std::int64_t,4> kFlowWindowsNs{100'000'000,250'000'000,500'000'000,1'000'000'000};

struct Features {
    bool valid{false};                 // BBO, mid and microprice are usable
    std::uint64_t depth_update_id{0}, last_trade_id{0};
    std::int64_t receive_mono_ns{0};   // depth event behind this book
    std::int64_t last_trade_ns{0};     // 0 until the first trade
    std::int64_t spread_ticks{0};
    double spread_bps{0};
    double mid_ticks{0};
    double microprice_ticks{0};
    double microprice_offset_bps{0};   // microprice minus mid
    std::array<double,5> obi{};        // top 1, 3, 5, 10, 20
    std::array<bool,5> obi_valid{};    // false when either side lacks N levels in the known range
    std::array<double,4> trade_imbalance{};  // signed / total aggressor quantity per window
    std::array<std::int64_t,4> ofi_steps{};  // L1 order-flow imbalance per window
    double trade_imbalance_1s{0};
};

class FeatureEngine {
public:
    void reset() noexcept;
    void on_trade(const AggTrade& trade) noexcept;
    // Called after every applied depth event; tracks best-level changes for OFI.
    void on_book(const OrderBook& book, std::int64_t receive_ns) noexcept;
    [[nodiscard]] Features compute(const OrderBook& book, std::int64_t now_ns) const noexcept;
private:
    struct Sample { std::int64_t ns; std::int64_t value; };
    // Allocated once at construction; keeps the engine small enough for the stack.
    struct Ring {
        std::vector<Sample> items=std::vector<Sample>(4096);
        std::size_t next{0}, count{0};
        void push(Sample s) noexcept;
        void clear() noexcept { next=0; count=0; }
    };
    Ring trades_, ofi_;
    std::uint64_t last_trade_id_{0};
    std::int64_t last_trade_ns_{0};
    bool have_top_{false};
    Level top_bid_{}, top_ask_{};
};
} // namespace bem
