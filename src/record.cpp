#include "bem/record.hpp"
#include "bem/json.hpp"
#include <array>
#include <filesystem>
#include <stdexcept>

namespace bem {
namespace {
constexpr std::uint32_t kMagicV2=0x324D4542; // "BEM2" little endian
constexpr std::uint32_t kMagicV3=0x334D4542; // "BEM3" little endian
struct HeaderV2 {
    std::uint32_t magic, size, crc;
    std::uint8_t kind, reserved[3];
    std::int64_t mono_ns, utc_ns;
};
static_assert(sizeof(HeaderV2)==32);
struct HeaderV3 {
    std::uint32_t magic, size, crc;
    std::uint8_t kind, reserved[3];
    std::uint64_t seq;
    std::int64_t mono_ns, utc_ns;
};
static_assert(sizeof(HeaderV3)==40);
constexpr auto kCrcTable=[]{
    std::array<std::uint32_t,256> table{};
    for(std::uint32_t i=0;i<256;++i){
        std::uint32_t c=i;
        for(int k=0;k<8;++k) c=(c>>1)^(0xEDB88320u & (0u-(c&1u)));
        table[i]=c;
    }
    return table;
}();
std::uint32_t crc_update(std::uint32_t crc,const void* data,std::size_t n) {
    const auto* p=static_cast<const unsigned char*>(data);
    for(std::size_t i=0;i<n;++i) crc=(crc>>8)^kCrcTable[(crc^p[i])&0xFFu];
    return crc;
}
std::uint32_t checksum_v2(std::string_view payload) {
    return ~crc_update(0xFFFFFFFFu,payload.data(),payload.size());
}
std::uint32_t checksum_v3(HeaderV3 h,std::string_view payload) {
    h.crc=0;
    return ~crc_update(crc_update(0xFFFFFFFFu,&h,sizeof(h)),payload.data(),payload.size());
}
bool valid_kind(std::uint8_t kind) {
    return kind>=1 && kind<=static_cast<std::uint8_t>(RecordKind::Heartbeat);
}
bool ingress_kind(RecordKind kind){
    return kind==RecordKind::DepthDelta || kind==RecordKind::BookTicker ||
           kind==RecordKind::AggTrade || kind==RecordKind::MarkPrice || kind==RecordKind::Heartbeat;
}
bool reconnect_reason(std::string_view reason){
    return reason=="scheduled" || reason=="public_stream" || reason=="market_stream" ||
           reason=="bbo_mismatch" || reason=="depth_invalid" || reason=="bootstrap_timeout";
}
}
std::string reconnect_control_payload(std::uint64_t generation,std::string_view reason){
    if(generation==0 || !reconnect_reason(reason))throw std::invalid_argument("invalid reconnect control");
    return "{\"event\":\"reconnect\",\"generation\":"+std::to_string(generation)+
           ",\"reason\":\""+std::string(reason)+"\"}";
}
std::uint64_t parse_reconnect_control(std::string_view payload){
    const auto event=json_member(payload,"event"),generation=json_member(payload,"generation");
    const auto reason=json_member(payload,"reason");
    if(event.empty() || generation.empty() || reason.empty() ||
       json_string(event)!="reconnect")throw std::invalid_argument("invalid reconnect control");
    const auto number=json_u64(generation);
    if(number==0 || !reconnect_reason(json_string(reason)))throw std::invalid_argument("invalid reconnect control");
    return number;
}
std::string heartbeat_payload(std::string_view stream,std::int64_t rtt_ns){
    if((stream!="public" && stream!="market") || rtt_ns<0)throw std::invalid_argument("invalid heartbeat");
    return "{\"stream\":\""+std::string(stream)+"\",\"rtt_ns\":"+std::to_string(rtt_ns)+"}";
}
std::string_view parse_heartbeat_stream(std::string_view payload){
    const auto stream=json_member(payload,"stream");
    if(stream.empty())throw std::invalid_argument("invalid heartbeat record");
    const auto name=json_string(stream);
    if(name!="public" && name!="market")throw std::invalid_argument("invalid heartbeat record");
    return name;
}
std::string fingerprint(std::string_view text){
    std::uint64_t hash=0xcbf29ce484222325ull;
    for(unsigned char c:text){hash^=c;hash*=0x100000001b3ull;}
    constexpr char digits[]="0123456789abcdef";
    std::string out="fnv1a64:";
    for(int shift=60;shift>=0;shift-=4)out.push_back(digits[(hash>>shift)&0xFu]);
    return out;
}
RecordWriter::RecordWriter(const std::string& path) {
    if(std::filesystem::exists(path))
        throw std::runtime_error("refusing to overwrite existing recording");
    out_.open(path,std::ios::binary|std::ios::trunc);
    if(!out_)throw std::runtime_error("cannot open recording for write");
}
void RecordWriter::append(RecordKind kind, std::string_view payload,
                          std::int64_t mono, std::int64_t utc, std::uint64_t seq) {
    if(payload.empty() || payload.size()>kMaxRecordPayload || mono<=0 || utc<=0 ||
       !valid_kind(static_cast<std::uint8_t>(kind)))
        throw std::invalid_argument("invalid record");
    if(ingress_kind(kind)!=(seq>0))throw std::invalid_argument("invalid record ingress sequence");
    HeaderV3 h{kMagicV3,static_cast<std::uint32_t>(payload.size()),0,
               static_cast<std::uint8_t>(kind),{0,0,0},seq,mono,utc};
    h.crc=checksum_v3(h,payload);
    out_.write(reinterpret_cast<const char*>(&h),sizeof(h));
    out_.write(payload.data(),static_cast<std::streamsize>(payload.size()));
    if(!out_)throw std::runtime_error("recording write failed");
}
void RecordWriter::flush() {out_.flush();if(!out_)throw std::runtime_error("recording flush failed");}
RecordReader::RecordReader(const std::string& path):in_(path,std::ios::binary) {
    if(!in_)throw std::runtime_error("cannot open recording for read");
}
bool RecordReader::next(RawRecord& r) {
    if(truncated_)return false;
    std::uint32_t magic=0;
    in_.read(reinterpret_cast<char*>(&magic),sizeof(magic));
    if(in_.gcount()==0 && in_.eof())return false;
    if(in_.gcount()!=sizeof(magic)){truncated_=true;return false;}
    const int version=magic==kMagicV3?3:magic==kMagicV2?2:0;
    if(version==0)throw std::runtime_error("invalid recording magic");
    if(version_!=0 && version_!=version)throw std::runtime_error("mixed recording formats");
    version_=version;
    auto read_rest=[&](auto& header){
        header.magic=magic;
        const auto rest=static_cast<std::streamsize>(sizeof(header)-sizeof(magic));
        in_.read(reinterpret_cast<char*>(&header)+sizeof(magic),rest);
        return in_.gcount()==rest;
    };
    HeaderV3 h{};
    if(version==3){
        if(!read_rest(h)){truncated_=true;return false;}
    }else{
        HeaderV2 old{};
        if(!read_rest(old)){truncated_=true;return false;}
        h={old.magic,old.size,old.crc,old.kind,{old.reserved[0],old.reserved[1],old.reserved[2]},
           0,old.mono_ns,old.utc_ns};
    }
    if(h.size==0 || h.size>kMaxRecordPayload || !valid_kind(h.kind) || h.mono_ns<=0 || h.utc_ns<=0)
        throw std::runtime_error("invalid recording header");
    if(version==3 && ingress_kind(static_cast<RecordKind>(h.kind))!=(h.seq>0))
        throw std::runtime_error("invalid recording ingress sequence");
    r.payload.resize(h.size);
    in_.read(r.payload.data(),h.size);
    if(in_.gcount()!=static_cast<std::streamsize>(h.size)){truncated_=true;return false;}
    if((version==3?checksum_v3(h,r.payload):checksum_v2(r.payload))!=h.crc)
        throw std::runtime_error("corrupt recording record");
    r.kind=static_cast<RecordKind>(h.kind);r.seq=h.seq;
    r.receive_mono_ns=h.mono_ns;r.receive_utc_ns=h.utc_ns;
    return true;
}
} // namespace bem
