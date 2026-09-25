#include "bem/clock.hpp"
#include "bem/json.hpp"
#include <algorithm>
#include <stdexcept>

namespace bem {
ClockEstimate estimate_clock(const ClockSample& s) {
    if(s.server_ms<=0 || s.request_utc_ns<=0 || s.response_utc_ns<s.request_utc_ns)
        throw std::invalid_argument("invalid clock sample");
    const auto half_trip=(s.response_utc_ns-s.request_utc_ns)/2;
    return {s.server_ms*1'000'000-(s.request_utc_ns+half_trip),half_trip,1};
}
std::string clock_sync_payload(const ClockSample& s) {
    (void)estimate_clock(s);
    return R"({"server_ms":)"+std::to_string(s.server_ms)+R"(,"request_utc_ns":)"+
           std::to_string(s.request_utc_ns)+R"(,"response_utc_ns":)"+std::to_string(s.response_utc_ns)+"}";
}
ClockSample parse_clock_sync(std::string_view payload) {
    const auto field=[&](std::string_view name){
        const auto token=json_member(payload,name);
        if(token.empty())throw std::invalid_argument("missing clock sync field: "+std::string(name));
        return json_i64(token);
    };
    ClockSample s{field("server_ms"),field("request_utc_ns"),field("response_utc_ns")};
    (void)estimate_clock(s);
    return s;
}
void StreamStats::arrived(std::int64_t mono) noexcept {
    ++count;
    if(last_receive_ns>0 && mono>last_receive_ns)max_gap_ns=std::max(max_gap_ns,mono-last_receive_ns);
    last_receive_ns=std::max(last_receive_ns,mono);
}
void StreamStats::aged_by(std::int64_t utc,std::int64_t event_ms,const ClockEstimate& clock) noexcept {
    if(clock.samples==0 || event_ms<=0 || utc<=0)return;
    ++aged;
    const auto age_ns=utc+clock.offset_ns-event_ms*1'000'000;
    if(age_ns<0){++negative_age;return;}
    age.observe(age_ns);
}
std::int64_t exchange_to_mono(std::int64_t mono,std::int64_t utc,std::int64_t exchange_ms,
                              const ClockEstimate& clock) noexcept {
    if(clock.samples==0 || utc<=0 || exchange_ms<=0)return mono;
    return mono-std::max<std::int64_t>(0,utc+clock.offset_ns-exchange_ms*1'000'000);
}
void align_event_time(DepthDelta& d,std::int64_t utc,const ClockEstimate& clock) noexcept {
    d.event_mono_ns=exchange_to_mono(d.receive_mono_ns,utc,d.exchange_time_ms,clock);
}
void align_event_time(BookTicker& t,std::int64_t utc,const ClockEstimate& clock) noexcept {
    t.event_mono_ns=exchange_to_mono(t.receive_mono_ns,utc,t.exchange_time_ms,clock);
}
void align_event_time(AggTrade& t,std::int64_t utc,const ClockEstimate& clock) noexcept {
    const auto push_delay=std::max<std::int64_t>(0,t.event_time_ms-t.exchange_time_ms)*1'000'000;
    t.event_mono_ns=exchange_to_mono(t.receive_mono_ns,utc,t.event_time_ms,clock)-push_delay;
}
std::size_t stream_index(RecordKind kind) noexcept {
    switch(kind){
    case RecordKind::DepthDelta:return 0;
    case RecordKind::BookTicker:return 1;
    case RecordKind::AggTrade:return 2;
    case RecordKind::MarkPrice:return 3;
    default:return 4;
    }
}
} // namespace bem
