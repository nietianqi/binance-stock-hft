#include "bem/live_ledger.hpp"
#include <cassert>
#include <filesystem>
#include <stdexcept>

using namespace bem;
int main(){
    auto limits=LiveRiskLimits{};
    limits.hard_daily_loss_atoms=50*kAtomScale;
    limits.stop_new_loss_atoms=30*kAtomScale;
    limits.hard_cumulative_loss_atoms=200*kAtomScale;
    const auto path=(std::filesystem::temp_directory_path()/"bem_live_ledger_test.json").string();
    std::filesystem::remove(path);
    {
        LiveLedger ledger(path,limits);
        assert(!ledger.known_day());
        ledger.establish_day(20000,true,0);
        ledger.begin_order("bem-test-1");
        assert(ledger.unknown_orders());
        ledger.observe(20000,-50*kAtomScale,-50*kAtomScale);
        assert(ledger.hard_stop()&&ledger.stop_new());
    }
    {
        LiveLedger ledger(path,limits);
        assert(ledger.hard_stop()&&ledger.unknown_orders());
        ledger.observe(20000,0,0);
        assert(ledger.hard_stop()); // No same-day automatic restart on a rebound.
        bool blocked=false;
        try{ledger.establish_day(20001,true,0);}catch(const std::runtime_error&){blocked=true;}
        assert(blocked);
        ledger.resolve_order("bem-test-1");
        ledger.establish_day(20001,true,0);
        assert(!ledger.hard_stop()&&!ledger.stop_new());
        ledger.observe(20001,0,-200*kAtomScale);
        assert(ledger.cumulative_stop());
    }
    {
        LiveLedger ledger(path,limits);
        assert(ledger.cumulative_stop());
        ledger.establish_day(20002,true,0);
        ledger.observe(20002,0,0);
        assert(ledger.cumulative_stop());
    }
    std::filesystem::remove(path);
    const auto carried=(std::filesystem::temp_directory_path()/"bem_live_carried_position_test.json").string();
    std::filesystem::remove(carried);
    {
        LiveLedger ledger(carried,limits);
        ledger.establish_day(20003,false,0);
        assert(ledger.known_day()&&ledger.stop_new());
        ledger.establish_day(20003,true,0);
        assert(ledger.stop_new()); // A same-day restart cannot rearm a carried position.
        ledger.establish_day(20004,true,0);
        assert(!ledger.stop_new());
    }
    std::filesystem::remove(carried);
}
