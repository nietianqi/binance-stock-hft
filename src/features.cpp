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
    if(count==items.size() && s.ns>=items[next].ns &&
       s.ns-items[next].ns<=kFlowWindowsNs.back()){
        ++overflows;
        truncated_until_ns=s.ns+kFlowWindowsNs.back();
    }
    items[next] = s; next = (next + 1) % items.size(); count = std::min(count + 1, items.size());
}
void FeatureEngine::reset() noexcept {
    trades_.clear(); ofi_.clear(); last_trade_id_ = 0; last_trade_ns_ = 0; have_top_ = false; last_top_ = {};
}
void FeatureEngine::on_trade(const AggTrade& t) noexcept {
    // Binance m=true means buyer was maker, so the taker sold.
    trades_.push({t.receive_mono_ns, t.buyer_is_maker ? -t.qty_steps : t.qty_steps});
    last_trade_id_ = t.id; last_trade_ns_ = t.receive_mono_ns;
}
void FeatureEngine::on_top(const TopOfBook& top) noexcept {
    if (!top.valid()) { have_top_ = false; return; }
    if (have_top_) {
        // Cont, Kukanov and Stoikov L1 order-flow imbalance, in quantity steps.
        std::int64_t e = 0;
        if (top.bid_ticks >= last_top_.bid_ticks) e = saturating_add(e, top.bid_steps);
        if (top.bid_ticks <= last_top_.bid_ticks) e = saturating_add(e, -last_top_.bid_steps);
        if (top.ask_ticks <= last_top_.ask_ticks) e = saturating_add(e, -top.ask_steps);
        if (top.ask_ticks >= last_top_.ask_ticks) e = saturating_add(e, last_top_.ask_steps);
        if (e != 0) ofi_.push({top.receive_mono_ns, e});
    }
    last_top_ = top; have_top_ = true;
}
Features FeatureEngine::compute(const TopOfBook& top, const OrderBook& book, std::int64_t now_ns) const noexcept {
    Features f;
    f.last_trade_id = last_trade_id_; f.last_trade_ns = last_trade_ns_;
    const auto truncated_until=std::max(trades_.truncated_until_ns,ofi_.truncated_until_ns);
    f.flow_truncated=truncated_until>0 && now_ns<=truncated_until;
    if (book.state() != DataState::Synced || book.bids().empty() || book.asks().empty() || !top.valid()) return f;
    f.top_update_id = top.update_id; f.top_receive_ns = top.receive_mono_ns;
    f.top_from_ticker = top.source == TopOfBook::Source::Ticker;
    f.depth_update_id = book.last_update_id(); f.receive_mono_ns = book.last_receive_ns();
    f.spread_ticks = top.ask_ticks - top.bid_ticks;
    const auto bid = static_cast<double>(top.bid_ticks), ask = static_cast<double>(top.ask_ticks);
    const auto bid_qty = static_cast<double>(top.bid_steps), ask_qty = static_cast<double>(top.ask_steps);
    f.valid = true;
    f.mid_ticks = (bid + ask) / 2.0;
    f.microprice_ticks = (ask * bid_qty + bid * ask_qty) / (bid_qty + ask_qty);
    f.spread_bps = static_cast<double>(f.spread_ticks) / f.mid_ticks * 1e4;
    f.microprice_offset_bps = (f.microprice_ticks - f.mid_ticks) / f.mid_ticks * 1e4;
    f.obi[0] = (bid_qty - ask_qty) / (bid_qty + ask_qty); f.obi_valid[0] = true;
    const auto& b = book.bids(); const auto& a = book.asks();
    const auto known_bids = book.known_levels(true), known_asks = book.known_levels(false);
    for (std::size_t j = 1; j < kObiDepths.size(); ++j) {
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
