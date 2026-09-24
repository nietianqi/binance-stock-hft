#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace bem {
// Fixed storage telemetry: 1 us buckets to 1 ms, 100 us to 11 ms, then 1 ms to 1011 ms
// for network round trips. Quantiles are upper bounds for their bucket, not
// microbenchmark claims.
class LatencyHistogram {
public:
    void observe(std::int64_t ns) noexcept {
        if(ns<0)ns=0;
        std::size_t bin;
        if(ns<1'000'000)bin=static_cast<std::size_t>(ns/1000);
        else if(ns<11'000'000)bin=1000+static_cast<std::size_t>((ns-1'000'000)/100'000);
        else if(ns<1'011'000'000)bin=1100+static_cast<std::size_t>((ns-11'000'000)/1'000'000);
        else bin=2100;
        ++buckets_[bin];++count_;
        if(ns>max_ns_)max_ns_=ns;
    }
    [[nodiscard]] std::uint64_t count() const noexcept {return count_;}
    [[nodiscard]] std::int64_t max_ns() const noexcept {return max_ns_;}
    [[nodiscard]] std::int64_t quantile_upper_us(std::uint32_t permille) const noexcept {
        if(count_==0 || permille>1000)return 0;
        const auto target=(count_*permille+999)/1000;
        std::uint64_t seen=0;
        for(std::size_t i=0;i<buckets_.size();++i){
            seen+=buckets_[i];
            if(seen>=target){
                if(i<1000)return static_cast<std::int64_t>(i+1);
                if(i<1100)return 1000+static_cast<std::int64_t>((i-999)*100);
                if(i<2100)return 11'000+static_cast<std::int64_t>((i-1099)*1000);
                return max_ns_/1000+1;
            }
        }
        return 0;
    }
private:
    std::array<std::uint64_t,2101> buckets_{};
    std::uint64_t count_{0};
    std::int64_t max_ns_{0};
};
} // namespace bem
