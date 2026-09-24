#pragma once
#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>

namespace bem {
enum class RecordKind : std::uint8_t { ExchangeInfo=1, DepthSnapshot=2, DepthDelta=3,
                                       BookTicker=4, AggTrade=5, MarkPrice=6, Control=7,
                                       RunInfo=8 };
constexpr std::uint32_t kMaxRecordPayload=16*1024*1024;
struct RawRecord {
    RecordKind kind{};
    std::uint64_t seq{};  // capture ingress sequence; 0 for control records and BEM2 files
    std::int64_t receive_mono_ns{}, receive_utc_ns{};
    std::string payload;
};
// A seq=0 BEM3 Control record marks a capture connection generation boundary.
std::string reconnect_control_payload(std::uint64_t generation,std::string_view reason);
std::uint64_t parse_reconnect_control(std::string_view payload);
// BEM3 record: 40-byte little-endian header (magic, size, CRC32, kind, ingress sequence,
// monotonic and UTC receive time) and the raw payload. The CRC covers header and payload.
// BEM2 files (payload-only CRC, no sequence) remain readable.
class RecordWriter {
public:
    explicit RecordWriter(const std::string& path);
    void append(RecordKind kind, std::string_view payload, std::int64_t receive_mono_ns,
                std::int64_t receive_utc_ns, std::uint64_t seq = 0);
    void flush();
private:
    std::ofstream out_;
};
class RecordReader {
public:
    explicit RecordReader(const std::string& path);
    // False at end of file, or when the final record was cut short (crash, kill, disk
    // full). A damaged record anywhere else throws.
    bool next(RawRecord& record);
    [[nodiscard]] bool truncated_tail() const noexcept { return truncated_; }
    [[nodiscard]] int format_version() const noexcept { return version_; }
private:
    std::ifstream in_;
    bool truncated_{false};
    int version_{0};
};
} // namespace bem
