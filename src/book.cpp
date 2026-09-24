#include "bem/book.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace bem {
namespace {
constexpr std::int64_t kNoCeiling = std::numeric_limits<std::int64_t>::max();
}
OrderBook::OrderBook(std::size_t max_levels, std::size_t max_buffer, std::size_t snapshot_limit)
    : max_levels_(max_levels), max_buffer_(max_buffer), snapshot_limit_(snapshot_limit) {
    if (max_levels < 2 || max_buffer < 2 || snapshot_limit < 1 || snapshot_limit > max_levels)
        throw std::invalid_argument("book capacity too small");
    bids_.reserve(max_levels); asks_.reserve(max_levels); buffered_.reserve(max_buffer);
    reset();
}
void OrderBook::reset() {
    state_ = DataState::Buffering; pending_ = false; last_id_ = 0; last_receive_ns_ = 0; synced_ns_ = 0;
    bid_floor_ = 0; ask_ceiling_ = kNoCeiling;
    error_.clear(); bids_.clear(); asks_.clear(); buffered_.clear();
}
// Callers return right after a fault: it clears buffered_, which may own the event
// being processed.
bool OrderBook::fault(const char* reason) {
    state_ = DataState::Invalid; pending_ = false; error_ = reason;
    bids_.clear(); asks_.clear(); buffered_.clear();
    return false;
}
void OrderBook::discard_snapshot() {
    pending_ = false; last_id_ = 0; bid_floor_ = 0; ask_ceiling_ = kNoCeiling;
    bids_.clear(); asks_.clear(); ++stale_snapshots_;
}
bool OrderBook::known(bool bids, std::int64_t price) const noexcept {
    return bids ? price >= bid_floor_ : price <= ask_ceiling_;
}
std::size_t OrderBook::known_levels(bool bids) const noexcept {
    const auto& side = bids ? bids_ : asks_;
    const auto end = std::partition_point(side.begin(), side.end(),
        [&](const Level& l) { return known(bids, l.price_ticks); });
    return static_cast<std::size_t>(end - side.begin());
}
bool OrderBook::apply_levels(std::vector<Level>& side, const std::vector<Level>& updates, bool bids) {
    for (const auto& v : updates) {
        if (v.price_ticks <= 0 || v.qty_steps < 0) return false;
        auto better = [bids](const Level& a, std::int64_t price) {
            return bids ? a.price_ticks > price : a.price_ticks < price;
        };
        auto it = std::lower_bound(side.begin(), side.end(), v.price_ticks, better);
        const bool exists = it != side.end() && it->price_ticks == v.price_ticks;
        if (v.qty_steps == 0) { if (exists) side.erase(it); continue; }
        if (exists) { it->qty_steps = v.qty_steps; continue; }
        if (side.size() == max_levels_) {
            // Only levels outside the snapshot range may be dropped; they have no complete
            // history anyway. A side full of known levels is a real overflow.
            if (known(bids, side.back().price_ticks)) return false;
            ++pruned_;
            if (it == side.end()) continue;
            const auto at = static_cast<std::size_t>(it - side.begin());
            side.pop_back();
            it = side.begin() + static_cast<std::ptrdiff_t>(std::min(at, side.size()));
        }
        side.insert(it, v);
    }
    return true;
}
bool OrderBook::apply(const DepthDelta& d) {
    if (!apply_levels(bids_, d.bids, true) || !apply_levels(asks_, d.asks, false))
        return fault("invalid or over-capacity level");
    if (bids_.empty() || asks_.empty() || bids_.front().price_ticks >= asks_.front().price_ticks)
        return fault("empty or crossed order book");
    if (!known(true, bids_.front().price_ticks) || !known(false, asks_.front().price_ticks))
        return fault("book moved beyond snapshot depth");
    last_id_ = d.last; last_receive_ns_ = d.receive_mono_ns;
    return true;
}
OrderBook::Step OrderBook::step(const DepthDelta& d) {
    if (state_ == DataState::Synced) {
        // Once bridged, old or repeated events are anomalies, not silent drops (design §3, §6).
        if (d.last <= last_id_) { fault("duplicate or out-of-order depth event"); return Step::Fault; }
        if (d.previous != last_id_) { fault("pu sequence gap"); return Step::Fault; }
        return apply(d) ? Step::Applied : Step::Fault;
    }
    // A snapshot is pending and last_id_ holds its lastUpdateId.
    if (d.last < last_id_) { ++stale_events_; return Step::Dropped; }
    if (d.first > last_id_) return Step::TooOld;
    if (!apply(d)) return Step::Fault;
    state_ = DataState::Synced; pending_ = false; synced_ns_ = d.receive_mono_ns;
    return Step::Applied;
}
bool OrderBook::buffer_or_apply(const DepthDelta& d) {
    if (state_ == DataState::Invalid) return false;
    if (d.first == 0 || d.last < d.first || d.receive_mono_ns <= 0) return fault("malformed depth sequence");
    if (state_ == DataState::Buffering && !pending_) {
        if (buffered_.size() == max_buffer_) return fault("depth bootstrap buffer overflow");
        buffered_.push_back(d);
        return true;
    }
    switch (step(d)) {
    case Step::Fault: return false;
    case Step::Applied: case Step::Dropped: return true;
    case Step::TooOld: break;
    }
    // The pending snapshot predates the stream: keep this newer event and fetch again.
    discard_snapshot();
    buffered_.push_back(d);
    return true;
}
BridgeStatus OrderBook::seed(const DepthSnapshot& s) {
    if (state_ != DataState::Buffering || pending_) { fault("snapshot offered outside bootstrap"); return BridgeStatus::Failed; }
    if (s.last_update_id == 0) { fault("invalid snapshot update ID"); return BridgeStatus::Failed; }
    bids_.clear(); asks_.clear(); bid_floor_ = 0; ask_ceiling_ = kNoCeiling;
    if (!apply_levels(bids_, s.bids, true) || !apply_levels(asks_, s.asks, false)) {
        fault("invalid snapshot levels"); return BridgeStatus::Failed;
    }
    if (bids_.empty() || asks_.empty() || bids_.front().price_ticks >= asks_.front().price_ticks) {
        fault("empty or crossed snapshot"); return BridgeStatus::Failed;
    }
    // A side truncated at the request limit is complete only down to its last level.
    if (bids_.size() >= snapshot_limit_) bid_floor_ = bids_.back().price_ticks;
    if (asks_.size() >= snapshot_limit_) ask_ceiling_ = asks_.back().price_ticks;
    last_id_ = s.last_update_id; pending_ = true;
    // The first event with u >= lastUpdateId must have U <= lastUpdateId; every later
    // buffered event must continue the pu chain.
    for (std::size_t i = 0; i < buffered_.size(); ++i) {
        switch (step(buffered_[i])) {
        case Step::Fault: return BridgeStatus::Failed;
        case Step::Applied: case Step::Dropped: break;
        case Step::TooOld:
            buffered_.erase(buffered_.begin(), buffered_.begin() + static_cast<std::ptrdiff_t>(i));
            discard_snapshot();
            return BridgeStatus::SnapshotTooOld;
        }
    }
    buffered_.clear();
    if (state_ != DataState::Synced) return BridgeStatus::AwaitingEvents;
    synced_ns_ = last_receive_ns_;
    return BridgeStatus::Synced;
}
} // namespace bem
