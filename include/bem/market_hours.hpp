#pragma once
#include <array>
#include <cstdint>
#include <string_view>

namespace bem {
// Session of the underlying US equity at a UTC time, in New York time with US daylight
// saving rules (since 2007): pre 04:00-09:30, regular 09:30-16:00, post 16:00-20:00,
// overnight 20:00-04:00, weekend Friday 20:00 to Sunday 20:00. Exchange holidays and
// early closes are not modelled. "unknown" for a non-positive time.
inline constexpr std::array<std::string_view,6> kUsSessions{"regular","pre","post","overnight","weekend","unknown"};
std::string_view us_equity_session(std::int64_t utc_ns) noexcept;
} // namespace bem
