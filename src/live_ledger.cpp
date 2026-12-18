#include "bem/live_ledger.hpp"
#include "bem/json.hpp"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace bem {
namespace {
bool valid_id(std::string_view s){
    if(s.empty()||s.size()>36)return false;
    for(unsigned char c:s)if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||
                              (c>='0'&&c<='9')||c=='-'||c=='_'))return false;
    return true;
}
std::string required_string(std::string_view json,std::string_view key){
    const auto v=json_member(json,key);
    if(v.empty())throw std::runtime_error("live ledger corrupt");
    return std::string(json_string(v));
}
std::int64_t required_i64(std::string_view json,std::string_view key){
    const auto v=json_member(json,key);
    if(v.empty())throw std::runtime_error("live ledger corrupt");
    return json_i64(v);
}
bool required_bool(std::string_view json,std::string_view key){
    const auto v=json_member(json,key);
    if(v.empty())throw std::runtime_error("live ledger corrupt");
    return json_bool(v);
}
}
LiveLedger::LiveLedger(std::string path,LiveRiskLimits limits):path_(std::move(path)),limits_(std::move(limits)){
    if(path_.empty()||limits_.hard_daily_loss_atoms<=0||limits_.hard_cumulative_loss_atoms<=0)
        throw std::invalid_argument("invalid live ledger configuration");
    const auto parent=std::filesystem::path(path_).parent_path();
    if(!parent.empty())std::filesystem::create_directories(parent);
    const auto lock_path=path_+".lock";
#ifdef _WIN32
    lock_handle_=CreateFileA(lock_path.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL,nullptr);
    if(lock_handle_==INVALID_HANDLE_VALUE){lock_handle_=nullptr;throw std::runtime_error("live ledger already owned");}
#else
    lock_fd_=::open(lock_path.c_str(),O_CREAT|O_RDWR,0600);
    if(lock_fd_<0||flock(lock_fd_,LOCK_EX|LOCK_NB)!=0){
        if(lock_fd_>=0)::close(lock_fd_);lock_fd_=-1;throw std::runtime_error("live ledger already owned");
    }
#endif
    try{load();}
    catch(...){
#ifdef _WIN32
        CloseHandle(lock_handle_);lock_handle_=nullptr;
#else
        flock(lock_fd_,LOCK_UN);::close(lock_fd_);lock_fd_=-1;
#endif
        throw;
    }
}
LiveLedger::~LiveLedger(){
#ifdef _WIN32
    if(lock_handle_)CloseHandle(lock_handle_);
#else
    if(lock_fd_>=0){flock(lock_fd_,LOCK_UN);::close(lock_fd_);}
#endif
}
void LiveLedger::load(){
    if(!std::filesystem::exists(path_))return;
    std::ifstream file(path_,std::ios::binary);
    if(!file)throw std::runtime_error("live ledger unreadable");
    const std::string body(std::istreambuf_iterator<char>{file},{});
    if(body.size()>16384||required_string(body,"version")!="1")throw std::runtime_error("live ledger corrupt");
    day_=required_i64(body,"utc_day");
    daily_pnl_=required_i64(body,"daily_pnl_atoms");
    cumulative_pnl_=required_i64(body,"cumulative_pnl_atoms");
    hard_stop_=required_bool(body,"hard_stop");
    cumulative_stop_=required_bool(body,"cumulative_stop");
    stop_new_=required_bool(body,"stop_new");
    const auto pending=json_member(body,"pending_orders");
    if(pending.empty())throw std::runtime_error("live ledger corrupt");
    pending_=json_string_array(pending);
    if(day_<0||pending_.size()>128||
       std::any_of(pending_.begin(),pending_.end(),[](const auto& s){return !valid_id(s);} ))
        throw std::runtime_error("live ledger corrupt");
}
void LiveLedger::save(){
    std::string body="{\"version\":\"1\",\"utc_day\":"+std::to_string(day_)+
        ",\"daily_pnl_atoms\":"+std::to_string(daily_pnl_)+
        ",\"cumulative_pnl_atoms\":"+std::to_string(cumulative_pnl_)+
        ",\"hard_stop\":"+(hard_stop_?"true":"false")+
        ",\"cumulative_stop\":"+(cumulative_stop_?"true":"false")+
        ",\"stop_new\":"+(stop_new_?"true":"false")+",\"pending_orders\":[";
    for(std::size_t i=0;i<pending_.size();++i){if(i)body+=',';body+='"';body+=pending_[i];body+='"';}
    body+="]}\n";
    const auto temp=path_+".tmp";
    FILE* file=nullptr;
#ifdef _WIN32
    if(fopen_s(&file,temp.c_str(),"wb")!=0)throw std::runtime_error("live ledger write failed");
#else
    file=std::fopen(temp.c_str(),"wb");
    if(!file)throw std::runtime_error("live ledger write failed");
#endif
    const bool ok=std::fwrite(body.data(),1,body.size(),file)==body.size() && std::fflush(file)==0 &&
#ifdef _WIN32
                  _commit(_fileno(file))==0;
#else
                  fsync(fileno(file))==0;
#endif
    std::fclose(file);
    if(!ok)throw std::runtime_error("live ledger flush failed");
#ifdef _WIN32
    if(!MoveFileExA(temp.c_str(),path_.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("live ledger replace failed");
#else
    if(std::rename(temp.c_str(),path_.c_str())!=0)throw std::runtime_error("live ledger replace failed");
    const auto parent=std::filesystem::path(path_).parent_path();
    const auto parent_string=(parent.empty()?std::string("."):parent.string());
    const int fd=::open(parent_string.c_str(),O_RDONLY);
    if(fd<0||fsync(fd)!=0){if(fd>=0)::close(fd);throw std::runtime_error("live ledger directory flush failed");}
    ::close(fd);
#endif
}
void LiveLedger::establish_day(std::int64_t utc_day,bool flat,std::int64_t daily_pnl_atoms){
    if(utc_day<0)throw std::runtime_error("invalid UTC loss day");
    if(day_==utc_day)return;
    if(!pending_.empty())throw std::runtime_error("unresolved order prevents day rollover");
    day_=utc_day;daily_pnl_=daily_pnl_atoms;
    hard_stop_=daily_pnl_<=-limits_.hard_daily_loss_atoms;
    // A carried position may need another day to reach its profit exit. Block
    // new exposure for that day while continuing to manage the reduce-only exit.
    stop_new_=!flat||daily_pnl_<=-limits_.stop_new_loss_atoms;
    save();
}
void LiveLedger::observe(std::int64_t utc_day,std::int64_t daily_pnl_atoms,std::int64_t cumulative_pnl_atoms){
    if(day_!=utc_day)throw std::runtime_error("loss day not established");
    daily_pnl_=daily_pnl_atoms;cumulative_pnl_=cumulative_pnl_atoms;
    hard_stop_=hard_stop_||daily_pnl_<=-limits_.hard_daily_loss_atoms;
    cumulative_stop_=cumulative_stop_||cumulative_pnl_<=-limits_.hard_cumulative_loss_atoms;
    stop_new_=stop_new_||hard_stop_||cumulative_stop_||daily_pnl_<=-limits_.stop_new_loss_atoms;
    save();
}
void LiveLedger::begin_order(std::string_view client_id){
    if(!valid_id(client_id)||pending_.size()>=128||
       std::find(pending_.begin(),pending_.end(),client_id)!=pending_.end())
        throw std::invalid_argument("invalid or repeated client order id");
    pending_.emplace_back(client_id);save(); // Must complete before POST /order.
}
void LiveLedger::resolve_order(std::string_view client_id){
    const auto it=std::find(pending_.begin(),pending_.end(),client_id);
    if(it==pending_.end())throw std::invalid_argument("unknown client order id");
    pending_.erase(it);save();
}
} // namespace bem
