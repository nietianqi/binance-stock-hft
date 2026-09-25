#include "bem/replay.hpp"
#include <utility>

namespace bem {
bool ReplayReport::clean() const noexcept {
    return synced && !truncated_tail && !awaiting_reconnect && depth_resyncs==0 && bbo_mismatches==0;
}
int ReplayReport::exit_code() const noexcept {
    return clean()?0:synced_generations>0?3:2;
}
ReplayReport replay_recording(const std::string& path,const std::string& symbol,RecordingPlayer::Adjust adjust){
    RecordingPlayer player(path,symbol,std::move(adjust));
    std::int64_t now=0;
    ReplayReport report;
    static_cast<PlayerSummary&>(report)=player.run({},[&](const MarketEngine&,const PlayerEvent& ev){now=ev.now_ns;});
    const auto& engine=*player.engine();
    const auto& book=engine.book();
    report.synced=book.state()==DataState::Synced;
    report.health=engine.health(now);
    report.stale_events_dropped=book.stale_events_dropped();report.pruned_levels=book.pruned_levels();
    report.bbo_checks=engine.bbo_checks();report.bbo_mismatches=engine.bbo_mismatches();
    return report;
}
} // namespace bem
