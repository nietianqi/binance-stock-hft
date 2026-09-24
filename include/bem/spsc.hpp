#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <utility>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable:4324) // alignas padding is intended: one cache line per writer
#endif

namespace bem {
template<class T,std::size_t N> class SpscRing {
    static_assert(N>=2);
public:
    bool try_push(T&& value) {
        const auto head=head_.load(std::memory_order_relaxed);
        const auto next=(head+1)%N;
        if(next==tail_.load(std::memory_order_acquire))return false;
        slots_[head]=std::move(value);
        head_.store(next,std::memory_order_release);
        return true;
    }
    bool try_pop(T& out) {
        const auto tail=tail_.load(std::memory_order_relaxed);
        if(tail==head_.load(std::memory_order_acquire))return false;
        out=std::move(slots_[tail]);
        tail_.store((tail+1)%N,std::memory_order_release);
        return true;
    }
private:
    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};
    // Slots start on their own line so producer writes do not share tail_'s line.
    alignas(64) std::array<T,N> slots_{};
};
} // namespace bem

#ifdef _MSC_VER
#pragma warning(pop)
#endif
