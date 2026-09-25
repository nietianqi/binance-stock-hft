#pragma once
#include "bem/clock.hpp"
#include "bem/engine.hpp"
#include "bem/record.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace bem {
// One market record after the engine applied it.
struct PlayerEvent {
    const RawRecord* record{nullptr};
    std::int64_t now_ns{0};         // replay clock: the latest receive time, never backwards
    bool book_changed{false};       // a depth event or snapshot moved L2
    bool top_changed{false};        // the top of book moved (depth or bookTicker)
    std::int64_t event_ns{0};       // that change on the exchange timeline (local clock), 0 if unknown
    const AggTrade* trade{nullptr}; // an accepted trade, aligned to its trade time
    bool invalidated{false};        // the book became invalid here (BEM3 skips to the next Control)
    bool boundary{false};           // a Control record started a new connection generation
};
struct PlayerSummary {
    int format_version{0};
    std::string run_id{"-"},config_hash{"-"};
    bool recorded_config{false};    // engine budgets came from the recording's RunInfo
    EngineConfig config;
    std::uint64_t frames{0},depth{0},trades{0},snapshots{0},reconnects{0},heartbeats{0};
    std::uint64_t depth_resyncs{0},skipped_invalid_frames{0},clock_syncs{0},synced_generations{0};
    std::array<std::uint64_t,4> bridges{}; // indexed by BridgeStatus
    bool truncated_tail{false},awaiting_reconnect{false};
    ClockEstimate clock;                   // latest ClockSync record
    std::array<StreamStats,4> streams{};   // kStreamNames order
};
// Replays a BEM2/BEM3 recording through a MarketEngine with the checks every consumer
// shares: ingress sequence, generation boundaries, invalid intervals, clock samples,
// heartbeat liveness and exchange-time alignment. The engine uses the budgets recorded in
// RunInfo when present; adjust may change them. BEM2 has no generations, so an invalid
// book there throws.
class RecordingPlayer {
public:
    using Adjust=std::function<void(EngineConfig&)>;
    using Before=std::function<void(const MarketEngine&,std::int64_t now_ns)>;
    using After=std::function<void(const MarketEngine&,const PlayerEvent&)>;
    RecordingPlayer(std::string path,std::string symbol,Adjust adjust={});
    // before runs just ahead of each applied market record (e.g. to resolve what was due
    // on the previous book); after runs once the engine applied it. Either may be empty.
    PlayerSummary run(const Before& before={},const After& after={});
    [[nodiscard]] const MarketEngine* engine() const noexcept { return engine_.get(); }
private:
    std::string path_,symbol_;
    Adjust adjust_;
    std::unique_ptr<MarketEngine> engine_;
};
} // namespace bem
