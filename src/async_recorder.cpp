#include "bem/async_recorder.hpp"
#include <stdexcept>
#include <utility>

namespace bem {
AsyncRecorder::AsyncRecorder(const std::string& path,std::chrono::milliseconds flush_interval)
    :writer_(path),flush_interval_(flush_interval),worker_([this]{
    try {
        Pending item;
        bool dirty=false;
        auto last_flush=std::chrono::steady_clock::now();
        while(true){
            const auto observed=wake_generation_.load(std::memory_order_acquire);
            if(queue_.try_pop(item)){
                writer_.append(item.kind,item.payload,item.mono_ns,item.utc_ns,item.seq);
                item.payload.clear();dirty=true;
                continue;
            }
            // Bound what a crash or kill can lose to roughly one flush interval.
            if(dirty && std::chrono::steady_clock::now()-last_flush>=flush_interval_){
                writer_.flush();dirty=false;last_flush=std::chrono::steady_clock::now();
            }
            if(closing_.load(std::memory_order_acquire))break;
            std::unique_lock lock(mutex_);
            wake_.wait_for(lock,std::chrono::milliseconds(10),[&]{
                return closing_.load(std::memory_order_acquire) ||
                       wake_generation_.load(std::memory_order_acquire)!=observed;
            });
        }
        writer_.flush();
    }catch(const std::exception& e){
        {std::lock_guard lock(mutex_);error_=e.what();}
        failed_.store(true,std::memory_order_release);
    }
}) {}
AsyncRecorder::~AsyncRecorder(){
    closing_.store(true,std::memory_order_release);
    wake_.notify_one();
    if(worker_.joinable())worker_.join();
}
std::string AsyncRecorder::error() const {
    std::lock_guard lock(mutex_);
    return error_;
}
void AsyncRecorder::append(RecordKind kind,std::string payload,std::int64_t mono,std::int64_t utc,
                           std::uint64_t seq){
    if(failed())throw std::runtime_error("recorder failed: "+error());
    if(closing_.load(std::memory_order_acquire))throw std::runtime_error("recorder is closed");
    if(payload.empty() || mono<=0 || utc<=0)throw std::invalid_argument("invalid raw record");
    Pending item{kind,seq,mono,utc,std::move(payload)};
    if(!queue_.try_push(std::move(item)))throw std::runtime_error("recorder queue overflow");
    wake_generation_.fetch_add(1,std::memory_order_release);
    wake_.notify_one();
}
void AsyncRecorder::close(){
    closing_.store(true,std::memory_order_release);
    wake_.notify_one();
    if(worker_.joinable())worker_.join();
    if(failed())throw std::runtime_error("recorder failed: "+error());
}
} // namespace bem
