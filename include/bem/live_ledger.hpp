#pragma once
#include "bem/live_risk.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bem {
// Durable loss latches and send-before-ACK intents. One process owns the state file.
// Income and unrealized PnL supplied to observe() must be account-wide and reconciled.
class LiveLedger {
public:
    LiveLedger(std::string path,LiveRiskLimits limits);
    LiveLedger(const LiveLedger&)=delete;
    LiveLedger& operator=(const LiveLedger&)=delete;
    ~LiveLedger();
    void establish_day(std::int64_t utc_day,bool flat,std::int64_t daily_pnl_atoms);
    void observe(std::int64_t utc_day,std::int64_t daily_pnl_atoms,std::int64_t cumulative_pnl_atoms);
    void begin_order(std::string_view client_id);
    void resolve_order(std::string_view client_id);
    [[nodiscard]] bool known_day() const noexcept {return day_>=0;}
    [[nodiscard]] bool hard_stop() const noexcept {return hard_stop_;}
    [[nodiscard]] bool cumulative_stop() const noexcept {return cumulative_stop_;}
    [[nodiscard]] bool stop_new() const noexcept {return hard_stop_||cumulative_stop_||stop_new_;}
    [[nodiscard]] bool unknown_orders() const noexcept {return !pending_.empty();}
    [[nodiscard]] const std::vector<std::string>& pending_orders() const noexcept {return pending_;}
    [[nodiscard]] std::int64_t daily_pnl_atoms() const noexcept {return daily_pnl_;}
    [[nodiscard]] std::int64_t cumulative_pnl_atoms() const noexcept {return cumulative_pnl_;}
    [[nodiscard]] std::int64_t utc_day() const noexcept {return day_;}
private:
    void save();
    void load();
    std::string path_;
    LiveRiskLimits limits_;
    std::int64_t day_{-1},daily_pnl_{0},cumulative_pnl_{0};
    bool hard_stop_{false},cumulative_stop_{false},stop_new_{false};
    std::vector<std::string> pending_;
#ifdef _WIN32
    void* lock_handle_{nullptr};
#else
    int lock_fd_{-1};
#endif
};
} // namespace bem
