#pragma once
#include "bem/net.hpp"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace bem {
struct BinanceCredentials {std::string api_key,api_secret;};
// Environment takes precedence; the fallback file must be local and Git-ignored.
BinanceCredentials load_binance_credentials(const std::string& local_file);
std::string hmac_sha256_hex(std::string_view secret,std::string_view payload);
// Only the numeric exchange error is safe to put in operational logs.
std::optional<std::int64_t> binance_error_code(const HttpResponse& response) noexcept;
struct BinanceOrder {
    std::string symbol,client_id;
    bool buy{true},reduce_only{false},maker_only{true};
    std::string quantity,price;
};
class BinanceRest {
public:
    using Transport=std::function<HttpResponse(const HttpRequest&)>;
    BinanceRest(BinanceCredentials credentials,Transport transport=https_request);
    // The caller owns clock synchronization; offset must come from /fapi/v1/time.
    void set_server_offset_ms(std::int64_t offset);
    std::int64_t sync_time();
    HttpResponse signed_request(std::string_view method,std::string_view path,std::string_view parameters={});
    HttpResponse key_request(std::string_view method,std::string_view path);
    HttpResponse new_order(const BinanceOrder& order);
    HttpResponse query_order(std::string_view symbol,std::string_view client_id);
    HttpResponse find_order(std::string_view symbol,std::string_view client_id);
    HttpResponse all_orders(std::string_view symbol);
    HttpResponse all_orders(std::string_view symbol,std::int64_t start_ms,std::int64_t end_ms);
    HttpResponse cancel_order(std::string_view symbol,std::string_view client_id);
    HttpResponse cancel_all(std::string_view symbol);
    HttpResponse countdown_cancel_all(std::string_view symbol,std::int64_t milliseconds);
    HttpResponse open_orders(std::string_view symbol={});
    HttpResponse account();
    HttpResponse positions();
    HttpResponse position_mode();
    HttpResponse symbol_config(std::string_view symbol);
    HttpResponse commission_rate(std::string_view symbol);
    HttpResponse book_ticker(std::string_view symbol);
    HttpResponse income(std::int64_t start_ms,std::int64_t end_ms,int page=1);
    HttpResponse create_listen_key();
    HttpResponse keepalive_listen_key();
    HttpResponse close_listen_key();
private:
    BinanceCredentials credentials_;
    Transport transport_;
    std::int64_t offset_ms_{0};
    bool clock_synced_{false};
};
} // namespace bem
