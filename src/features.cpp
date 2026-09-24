#include "bem/features.hpp"
#include <algorithm>
#include <limits>

namespace bem {
namespace {
std::int64_t saturating_add(std::int64_t a,std::int64_t b) noexcept {
    constexpr auto max=std::numeric_limits<std::int64_t>::max();
    constexpr auto min=std::numeric_limits<std::int64_t>::min();
    if(b>0 && a>max-b)return max;
    if(b<0 && a<min-b)return min;
    return a+b;
}
// Samples are appended in receive order, so the scan stops at the widest window.
template<class Ring, class F> void scan(const Ring& r, std::int64_t now_ns, F&& add) {
    const auto n = r.items.size();
    for (std::size_t i = 0; i < r.count; ++i) {
        const auto& s = r.items[(r.next + n - 1 - i) % n];
        if (s.ns > now_ns) continue;
        const auto age = now_ns - s.ns;
        if (age > kFlowWindowsNs.back()) break;
        for (std::size_t w = 0; w < kFlowWindowsNs.size(); ++w)
            if (age <= kFlowWindowsNs[w]) add(w, s.value);
    }
}
}
void FeatureEngine::Ring::push(Sample s) noexcept {
    items[next] = s; next = (next + 1) % items.size(); count = std::min(count + 1, items.size());
}
void FeatureEngine::reset() noexcept {
    trades_.clear(); ofi_.clear(); last_trade_id_ = 0; last_trade_ns_ = 0; have_top_ = false;
}
void FeatureEngine::on_trade(const AggTrade& t) noexcept {
    // Binance m=true means buyer was maker, so the taker sold.
    trades_.push({t.receive_mono_ns, t.buyer_is_maker ? -t.qty_steps : t.qty_steps});
    last_trade_id_ = t.id; last_trade_ns_ = t.receive_mono_ns;
}
void FeatureEngine::on_book(const OrderBook& book, std::int64_t ns) noexcept {
    if (book.state() != DataState::Synced || book.bids().empty() || book.asks().empty()) { have_top_ = false; return; }
    const auto bid = book.bids().front(), ask = book.asks().front();
    if (have_top_) {
        // Cont, Kukanov and Stoikov L1 order-flow imbalance, in quantity steps.
        std::int64_t e = 0;
        if (bid.price_ticks >= top_bid_.price_ticks) e = saturating_add(e,bid.qty_steps);
        if (bid.price_ticks <= top_bid_.price_ticks) e = saturating_add(e,-top_bid_.qty_steps);
        if (ask.price_ticks <= top_ask_.price_ticks) e = saturating_add(e,-ask.qty_steps);
        if (ask.price_ticks >= top_ask_.price_ticks) e = saturating_add(e,top_ask_.qty_steps);
        if (e != 0) ofi_.push({ns, e});
    }
    top_bid_ = bid; top_ask_ = ask; have_top_ = true;
}
Features FeatureEngine::compute(const OrderBook& book, std::int64_t now_ns) const noexcept {
    Features f;
    f.last_trade_id = last_trade_id_; f.last_trade_ns = last_trade_ns_;
    if (book.state() != DataState::Synced || book.bids().empty() || book.asks().empty()) return f;
    const auto& b = book.bids(); const auto& a = book.asks();
    f.depth_update_id = book.last_update_id(); f.receive_mono_ns = book.last_receive_ns();
    f.spread_ticks = a[0].price_ticks - b[0].price_ticks;
    const auto bid = static_cast<double>(b[0].price_ticks), ask = static_cast<double>(a[0].price_ticks);
    const auto bid_qty = static_cast<double>(b[0].qty_steps), ask_qty = static_cast<double>(a[0].qty_steps);
    if (f.spread_ticks <= 0 || bid_qty + ask_qty <= 0) return f;
    f.valid = true;
    f.mid_ticks = (bid + ask) / 2.0;
    f.microprice_ticks = (ask * bid_qty + bid * ask_qty) / (bid_qty + ask_qty);
    f.spread_bps = static_cast<double>(f.spread_ticks) / f.mid_ticks * 1e4;
    f.microprice_offset_bps = (f.microprice_ticks - f.mid_ticks) / f.mid_ticks * 1e4;
    const auto known_bids = book.known_levels(true), known_asks = book.known_levels(false);
    for (std::size_t j = 0; j < kObiDepths.size(); ++j) {
        const auto n = kObiDepths[j];
        if (known_bids < n || known_asks < n) continue; // missing levels are invalid, not zero
        long double buy = 0, sell = 0;
        for (std::size_t i = 0; i < n; ++i) { buy += b[i].qty_steps; sell += a[i].qty_steps; }
        f.obi[j] = static_cast<double>((buy - sell) / (buy + sell));
        f.obi_valid[j] = true;
    }
    std::array<long double,4> signed_qty{}, total_qty{};
    scan(trades_, now_ns, [&](std::size_t w, std::int64_t v) {
        signed_qty[w] += v; total_qty[w] += v < 0 ? -static_cast<long double>(v) : v;
    });
    for (std::size_t w = 0; w < signed_qty.size(); ++w)
        if (total_qty[w] > 0) f.trade_imbalance[w] = static_cast<double>(signed_qty[w] / total_qty[w]);
    f.trade_imbalance_1s = f.trade_imbalance.back();
    scan(ofi_, now_ns, [&](std::size_t w, std::int64_t v) {
        f.ofi_steps[w]=saturating_add(f.ofi_steps[w],v);
    });
    return f;
}
} // namespace bem
