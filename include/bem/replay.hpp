#pragma once
#include "bem/player.hpp"
#include <cstdint>
#include <string>

namespace bem {
struct ReplayReport : PlayerSummary {
    bool synced{false};  // the final generation is synced
    Health health;       // at the last replayed record
    std::uint64_t stale_events_dropped{0},pruned_levels{0},bbo_checks{0},bbo_mismatches{0};
    // Complete, synced at the end, and no invalid interval or BBO mismatch.
    [[nodiscard]] bool clean() const noexcept;
    // 0 clean; 3 usable with caveats; 2 no generation ever synchronized.
    [[nodiscard]] int exit_code() const noexcept;
};
// Replays a BEM2 or BEM3 recording through the live book, feature and health code.
// Throws on corruption, ingress sequence gaps, wrong generation boundaries and, in BEM2,
// an invalid book. A truncated final record ends the replay and is reported.
ReplayReport replay_recording(const std::string& path,const std::string& symbol,
                              RecordingPlayer::Adjust adjust={});
} // namespace bem
