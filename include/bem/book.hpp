#pragma once
#include "bem/types.hpp"
#include <cstddef>
#include <string>
#include <vector>

namespace bem {
// USDⓈ-M local book: buffer diff events, bridge one REST snapshot, then require every
// event's pu to equal the previous u. A snapshot newer than everything buffered stays
// pending until the covering event arrives; one older than the buffered stream is
// dropped so the caller can fetch another.
class OrderBook {
public:
    explicit OrderBook(std::size_t max_levels = 4096, std::size_t max_buffer = 1024,
                       std::size_t snapshot_limit = 1000);
    void reset();
    bool buffer_or_apply(const DepthDelta& delta);
    BridgeStatus seed(const DepthSnapshot& snapshot);
    [[nodiscard]] DataState state() const noexcept { return state_; }
    [[nodiscard]] bool awaiting_snapshot() const noexcept { return state_ == DataState::Buffering && !pending_; }
    [[nodiscard]] bool pending_snapshot() const noexcept { return pending_; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] std::uint64_t last_update_id() const noexcept { return last_id_; }
    [[nodiscard]] std::int64_t last_receive_ns() const noexcept { return last_receive_ns_; }
    [[nodiscard]] std::int64_t synced_receive_ns() const noexcept { return synced_ns_; }
    [[nodiscard]] const std::vector<Level>& bids() const noexcept { return bids_; }
    [[nodiscard]] const std::vector<Level>& asks() const noexcept { return asks_; }
    // Leading levels inside the snapshot's price range. Deeper levels have no complete
    // history (design §6) and must not feed Top-N metrics.
    [[nodiscard]] std::size_t known_levels(bool bids) const noexcept;
    [[nodiscard]] std::uint64_t stale_events_dropped() const noexcept { return stale_events_; }
    [[nodiscard]] std::uint64_t stale_snapshots() const noexcept { return stale_snapshots_; }
    [[nodiscard]] std::uint64_t pruned_levels() const noexcept { return pruned_; }
private:
    enum class Step { Applied, Dropped, TooOld, Fault };
    Step step(const DepthDelta& delta);
    bool apply(const DepthDelta& delta);
    bool apply_levels(std::vector<Level>& side, const std::vector<Level>& updates, bool bids);
    [[nodiscard]] bool known(bool bids, std::int64_t price) const noexcept;
    void discard_snapshot();
    bool fault(const char* reason);
    std::size_t max_levels_, max_buffer_, snapshot_limit_;
    DataState state_{DataState::Buffering};
    bool pending_{false};
    std::uint64_t last_id_{0};
    std::int64_t last_receive_ns_{0}, synced_ns_{0};
    std::int64_t bid_floor_{0}, ask_ceiling_{0};
    std::uint64_t stale_events_{0}, stale_snapshots_{0}, pruned_{0};
    std::string error_;
    std::vector<Level> bids_, asks_;
    std::vector<DepthDelta> buffered_;
};
} // namespace bem
