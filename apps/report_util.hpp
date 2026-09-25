#pragma once
#include "bem/clock.hpp"
#include "bem/latency.hpp"
#include "bem/player.hpp"
#include <array>
#include <charconv>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace bem_app {
inline std::int64_t parse_int(std::string_view text,std::int64_t minimum,std::int64_t maximum,std::string_view label){
    std::int64_t value=0;const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),value);
    if(error!=std::errc{} || end!=text.data()+text.size() || value<minimum || value>maximum)
        throw std::invalid_argument(std::string(label)+" must be an integer from "+std::to_string(minimum)+
                                    " to "+std::to_string(maximum));
    return value;
}
inline double parse_double(std::string_view text,double minimum,double maximum,std::string_view label){
    double value=0;const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),value);
    if(error!=std::errc{} || end!=text.data()+text.size() || !(value>=minimum && value<=maximum))
        throw std::invalid_argument(std::string(label)+" must be a number from "+std::to_string(minimum)+
                                    " to "+std::to_string(maximum));
    return value;
}
// --name=value split; name empty when the argument is not an option.
inline std::pair<std::string_view,std::string_view> split_option(std::string_view arg){
    const auto eq=arg.find('=');
    if(!arg.starts_with("--") || eq==std::string_view::npos)return {};
    return {arg.substr(2,eq-2),arg.substr(eq+1)};
}
// --liveness-ms, --depth-lag-ms and --stabilize-ms override the budgets recorded in
// RunInfo (or the defaults for recordings without them).
struct EngineOverrides {
    std::optional<std::int64_t> liveness_ns,depth_lag_ns,stabilize_ns;
    bool parse(std::string_view arg){
        const auto option=split_option(arg);
        const auto name=option.first,value=option.second; // captured below
        const auto ms=[&](std::string_view label){return parse_int(value,1,3'600'000,label)*1'000'000;};
        if(name=="liveness-ms")liveness_ns=ms("liveness-ms");
        else if(name=="depth-lag-ms")depth_lag_ns=ms("depth-lag-ms");
        else if(name=="stabilize-ms")stabilize_ns=parse_int(value,0,3'600'000,"stabilize-ms")*1'000'000;
        else return false;
        return true;
    }
    [[nodiscard]] bem::RecordingPlayer::Adjust adjust() const {
        return [o=*this](bem::EngineConfig& c){
            if(o.liveness_ns)c.public_liveness_ns=*o.liveness_ns;
            if(o.depth_lag_ns)c.depth_lag_ns=*o.depth_lag_ns;
            if(o.stabilize_ns)c.stabilize_ns=*o.stabilize_ns;
        };
    }
};
inline void print_engine_config(const bem::PlayerSummary& s){
    std::cout<<"engine_config source="<<(s.recorded_config?"recording":"defaults")<<" hash="<<s.config_hash
             <<" liveness_ms="<<s.config.public_liveness_ns/1'000'000<<" depth_lag_ms="<<s.config.depth_lag_ns/1'000'000
             <<" stabilize_ms="<<s.config.stabilize_ns/1'000'000<<"\n";
}
inline void print_histogram(std::string_view name,const bem::LatencyHistogram& h){
    std::cout<<name<<"_us_upper p50="<<h.quantile_upper_us(500)
             <<" p99="<<h.quantile_upper_us(990)
             <<" p99.9="<<h.quantile_upper_us(999)
             <<" max="<<(h.max_ns()+999)/1000<<" samples="<<h.count()<<"\n";
}
inline void print_clock(const bem::ClockEstimate& clock){
    std::cout<<"clock samples="<<clock.samples;
    if(clock.samples)std::cout<<" offset_ms="<<static_cast<double>(clock.offset_ns)/1e6
                              <<" uncertainty_ms="<<static_cast<double>(clock.uncertainty_ns)/1e6;
    std::cout<<"\n";
}
// Arrival gaps on the local clock and clock-corrected message age per stream.
inline void print_streams(const std::array<bem::StreamStats,4>& streams){
    for(std::size_t i=0;i<streams.size();++i){
        const auto& s=streams[i];
        std::cout<<"stream "<<bem::kStreamNames[i]<<" count="<<s.count<<" max_gap_ms="<<s.max_gap_ns/1'000'000;
        if(s.aged)std::cout<<" age_us_upper p50="<<s.age.quantile_upper_us(500)
                           <<" p99="<<s.age.quantile_upper_us(990)
                           <<" max="<<(s.age.max_ns()+999)/1000<<" negative="<<s.negative_age;
        std::cout<<"\n";
    }
}
} // namespace bem_app
