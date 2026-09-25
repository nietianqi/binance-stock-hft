#include "bem/market_hours.hpp"
#include <chrono>

namespace bem {
std::string_view us_equity_session(std::int64_t utc_ns) noexcept {
    using namespace std::chrono;
    if(utc_ns<=0)return "unknown";
    const sys_time<nanoseconds> t{nanoseconds{utc_ns}};
    const auto y=year_month_day{floor<days>(t)}.year();
    // EDT from 02:00 EST on the second Sunday of March to 02:00 EDT on the first Sunday of November.
    const auto dst_start=sys_days{y/March/Sunday[2]}+hours{7};
    const auto dst_end=sys_days{y/November/Sunday[1]}+hours{6};
    const auto local=t-(t>=dst_start && t<dst_end?hours{4}:hours{5});
    const auto day=floor<days>(local);
    const weekday wd{day};
    const auto minute=duration_cast<minutes>(local-day).count();
    if((wd==Friday && minute>=20*60) || wd==Saturday || (wd==Sunday && minute<20*60))return "weekend";
    if(minute<4*60)return "overnight";
    if(minute<9*60+30)return "pre";
    if(minute<16*60)return "regular";
    if(minute<20*60)return "post";
    return "overnight";
}
} // namespace bem
