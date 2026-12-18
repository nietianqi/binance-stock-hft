#include "bem/binance_rest.hpp"
#include "bem/json.hpp"
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/hmac.h>
#endif

namespace bem {
namespace {
std::int64_t now_ms(){
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
bool token(std::string_view s){
    if(s.empty() || s.size()>36)return false;
    for(unsigned char c:s)if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||
                               (c>='0'&&c<='9')||c=='_'||c=='-'))return false;
    return true;
}
std::string environment(std::string_view name){
#ifdef _WIN32
    char* value=nullptr;std::size_t size=0;
    if(_dupenv_s(&value,&size,std::string(name).c_str())!=0)return {};
    std::string result=value?value:"";
    std::free(value);return result;
#else
    const char* value=std::getenv(std::string(name).c_str());
    return value?value:"";
#endif
}
bool symbol_token(std::string_view s){
    if(s.empty() || s.size()>24)return false;
    for(unsigned char c:s)if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')))return false;
    return true;
}
void require_symbol(std::string_view s){if(!symbol_token(s))throw std::invalid_argument("invalid symbol");}
void require_id(std::string_view s){if(!token(s))throw std::invalid_argument("invalid client order id");}
std::string pct(std::string_view s){
    static constexpr char hex[]="0123456789ABCDEF";
    std::string out;out.reserve(s.size()*3);
    for(unsigned char c:s){
        if((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.')out.push_back(c);
        else {out.push_back('%');out.push_back(hex[c>>4]);out.push_back(hex[c&15]);}
    }
    return out;
}
std::string checked_decimal(std::string_view s){
    if(s.empty() || s.size()>32)throw std::invalid_argument("invalid decimal");
    bool dot=false,digit=false;
    for(char c:s){if(c=='.' && !dot){dot=true;continue;}
        if(c<'0'||c>'9')throw std::invalid_argument("invalid decimal");digit=true;}
    if(!digit)throw std::invalid_argument("invalid decimal");
    return std::string(s);
}
}
BinanceCredentials load_binance_credentials(const std::string& local_file){
    BinanceCredentials c;
    c.api_key=environment("BINANCE_API_KEY");
    c.api_secret=environment("BINANCE_API_SECRET");
    if(c.api_key.empty() || c.api_secret.empty()){
        std::ifstream file(local_file,std::ios::binary);
        if(!file)throw std::runtime_error("Binance credentials unavailable");
        std::string body(std::istreambuf_iterator<char>{file},{});
        if(body.size()>4096)throw std::runtime_error("Binance credential file too large");
        c.api_key=std::string(json_string(json_member(body,"BINANCE_API_KEY")));
        c.api_secret=std::string(json_string(json_member(body,"BINANCE_API_SECRET")));
    }
    if(c.api_key.empty()||c.api_secret.empty())throw std::runtime_error("Binance credentials unavailable");
    return c;
}
std::string hmac_sha256_hex(std::string_view secret,std::string_view payload){
    unsigned char digest[32]{};
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm=nullptr;
    BCRYPT_HASH_HANDLE hash=nullptr;
    if(BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,BCRYPT_ALG_HANDLE_HMAC_FLAG)<0)
        throw std::runtime_error("HMAC initialization failed");
    const auto close_algorithm=[&]{BCryptCloseAlgorithmProvider(algorithm,0);};
    if(BCryptCreateHash(algorithm,&hash,nullptr,0,reinterpret_cast<PUCHAR>(const_cast<char*>(secret.data())),
                        static_cast<ULONG>(secret.size()),0)<0){close_algorithm();throw std::runtime_error("HMAC initialization failed");}
    const bool ok=BCryptHashData(hash,reinterpret_cast<PUCHAR>(const_cast<char*>(payload.data())),
                                 static_cast<ULONG>(payload.size()),0)>=0 &&
                  BCryptFinishHash(hash,digest,sizeof(digest),0)>=0;
    BCryptDestroyHash(hash);close_algorithm();
    if(!ok)throw std::runtime_error("HMAC failed");
#else
    unsigned int size=0;
    if(!HMAC(EVP_sha256(),secret.data(),static_cast<int>(secret.size()),
             reinterpret_cast<const unsigned char*>(payload.data()),payload.size(),digest,&size)||size!=32)
        throw std::runtime_error("HMAC failed");
#endif
    static constexpr char hex[]="0123456789abcdef";
    std::string out;out.reserve(64);
    for(unsigned char c:digest){out.push_back(hex[c>>4]);out.push_back(hex[c&15]);}
    return out;
}
std::optional<std::int64_t> binance_error_code(const HttpResponse& response) noexcept{
    if(response.status==200||response.body.empty())return std::nullopt;
    try{
        const auto code=json_member(response.body,"code");
        if(code.empty())return std::nullopt;
        return json_i64(code);
    }catch(...){return std::nullopt;}
}
BinanceRest::BinanceRest(BinanceCredentials credentials,Transport transport)
    :credentials_(std::move(credentials)),transport_(std::move(transport)){
    if(credentials_.api_key.empty()||credentials_.api_secret.empty()||!transport_)
        throw std::invalid_argument("missing Binance transport or credentials");
}
void BinanceRest::set_server_offset_ms(std::int64_t offset){
    if(offset < -30000 || offset > 30000)throw std::runtime_error("Binance clock offset too large");
    offset_ms_=offset;clock_synced_=true;
}
std::int64_t BinanceRest::sync_time(){
    const auto before=now_ms();
    const auto r=transport_(HttpRequest{"GET","fapi.binance.com","/fapi/v1/time",{}, {}});
    const auto after=now_ms();
    if(r.status!=200)throw std::runtime_error("Binance time request failed");
    const auto server=json_i64(json_member(r.body,"serverTime"));
    if(after-before>2000)throw std::runtime_error("Binance time uncertainty too high");
    const auto midpoint=before+(after-before)/2;
    set_server_offset_ms(server-midpoint);
    return offset_ms_;
}
HttpResponse BinanceRest::signed_request(std::string_view method,std::string_view path,std::string_view parameters){
    if(!clock_synced_)throw std::runtime_error("Binance clock not synchronized");
    if(method!="GET" && method!="POST" && method!="DELETE")throw std::invalid_argument("unsupported signed method");
    if(path.empty()||path[0]!='/'||path.find('?')!=std::string_view::npos||
       parameters.find_first_of("\r\n?#")!=std::string_view::npos)throw std::invalid_argument("invalid signed endpoint");
    std::string query(parameters);
    if(!query.empty())query+='&';
    query+="recvWindow=5000&timestamp="+std::to_string(now_ms()+offset_ms_);
    query+="&signature="+hmac_sha256_hex(credentials_.api_secret,query);
    HttpRequest req;
    req.method=method;req.host="fapi.binance.com";req.headers={{"X-MBX-APIKEY",credentials_.api_key}};
    if(method=="POST"){
        req.path=path;req.body=std::move(query);
        req.headers.emplace_back("Content-Type","application/x-www-form-urlencoded");
    }else req.path=std::string(path)+"?"+query;
    return transport_(req); // A transport failure is ambiguous for writes. Never retry here.
}
HttpResponse BinanceRest::key_request(std::string_view method,std::string_view path){
    if(method!="POST" && method!="PUT" && method!="DELETE")throw std::invalid_argument("invalid key-only method");
    if(path!="/fapi/v1/listenKey")throw std::invalid_argument("invalid key-only endpoint");
    return transport_(HttpRequest{std::string(method),"fapi.binance.com",std::string(path),
                                  {{"X-MBX-APIKEY",credentials_.api_key}}, {}});
}
HttpResponse BinanceRest::new_order(const BinanceOrder& o){
    require_symbol(o.symbol);require_id(o.client_id);
    if(!o.maker_only)throw std::invalid_argument("maker-only order policy");
    std::string p="symbol="+o.symbol+"&side="+(o.buy?"BUY":"SELL")+
        "&positionSide=BOTH&type=LIMIT"+
        "&quantity="+pct(checked_decimal(o.quantity))+"&newClientOrderId="+pct(o.client_id)+
        "&reduceOnly="+(o.reduce_only?"true":"false");
    p+="&timeInForce=GTX&price="+pct(checked_decimal(o.price));
    return signed_request("POST","/fapi/v1/order",p);
}
HttpResponse BinanceRest::query_order(std::string_view symbol,std::string_view client_id){
    require_symbol(symbol);require_id(client_id);
    return signed_request("GET","/fapi/v1/order","symbol="+std::string(symbol)+"&origClientOrderId="+pct(client_id));
}
HttpResponse BinanceRest::all_orders(std::string_view symbol){
    require_symbol(symbol);
    return signed_request("GET","/fapi/v1/allOrders","symbol="+std::string(symbol)+"&limit=1000");
}
HttpResponse BinanceRest::all_orders(std::string_view symbol,std::int64_t start_ms,std::int64_t end_ms){
    require_symbol(symbol);
    if(start_ms<=0||end_ms<start_ms||end_ms-start_ms>=7LL*86'400'000)
        throw std::invalid_argument("invalid order history window");
    return signed_request("GET","/fapi/v1/allOrders","symbol="+std::string(symbol)+
        "&startTime="+std::to_string(start_ms)+"&endTime="+std::to_string(end_ms)+"&limit=1000");
}
HttpResponse BinanceRest::find_order(std::string_view symbol,std::string_view client_id){
    auto direct=query_order(symbol,client_id);
    if(direct.status==200||(direct.status!=400&&direct.status!=404))return direct;
    auto history=all_orders(symbol);
    if(history.status!=200)return history;
    for(const auto entry:json_array_elements(history.body,1000)){
        if(json_string(json_member(entry,"clientOrderId"))==client_id){
            history.body=std::string(entry);
            return history;
        }
    }
    return direct; // No matching exchange record: leave the WAL intent unresolved.
}
HttpResponse BinanceRest::cancel_order(std::string_view symbol,std::string_view client_id){
    require_symbol(symbol);require_id(client_id);
    return signed_request("DELETE","/fapi/v1/order","symbol="+std::string(symbol)+"&origClientOrderId="+pct(client_id));
}
HttpResponse BinanceRest::cancel_all(std::string_view symbol){
    require_symbol(symbol);
    return signed_request("DELETE","/fapi/v1/allOpenOrders","symbol="+std::string(symbol));
}
HttpResponse BinanceRest::countdown_cancel_all(std::string_view symbol,std::int64_t milliseconds){
    require_symbol(symbol);
    if(milliseconds!=0&&(milliseconds<1000||milliseconds>120000))
        throw std::invalid_argument("invalid cancel countdown");
    return signed_request("POST","/fapi/v1/countdownCancelAll",
                          "symbol="+std::string(symbol)+"&countdownTime="+std::to_string(milliseconds));
}
HttpResponse BinanceRest::open_orders(std::string_view symbol){
    if(symbol.empty())return signed_request("GET","/fapi/v1/openOrders");
    require_symbol(symbol);
    return signed_request("GET","/fapi/v1/openOrders","symbol="+std::string(symbol));
}
HttpResponse BinanceRest::account(){return signed_request("GET","/fapi/v2/account");}
HttpResponse BinanceRest::positions(){return signed_request("GET","/fapi/v3/positionRisk");}
HttpResponse BinanceRest::position_mode(){return signed_request("GET","/fapi/v1/positionSide/dual");}
HttpResponse BinanceRest::symbol_config(std::string_view symbol){require_symbol(symbol);return signed_request("GET","/fapi/v1/symbolConfig","symbol="+std::string(symbol));}
HttpResponse BinanceRest::commission_rate(std::string_view symbol){require_symbol(symbol);return signed_request("GET","/fapi/v1/commissionRate","symbol="+std::string(symbol));}
HttpResponse BinanceRest::book_ticker(std::string_view symbol){
    require_symbol(symbol);
    return transport_(HttpRequest{"GET","fapi.binance.com",
        "/fapi/v1/ticker/bookTicker?symbol="+std::string(symbol),{}, {}});
}
HttpResponse BinanceRest::income(std::int64_t start_ms,std::int64_t end_ms,int page){
    if(start_ms<=0||end_ms<start_ms||page<1||page>100)throw std::invalid_argument("invalid income window");
    return signed_request("GET","/fapi/v1/income","startTime="+std::to_string(start_ms)+"&endTime="+std::to_string(end_ms)+"&page="+std::to_string(page)+"&limit=1000");
}
HttpResponse BinanceRest::create_listen_key(){return key_request("POST","/fapi/v1/listenKey");}
HttpResponse BinanceRest::keepalive_listen_key(){return key_request("PUT","/fapi/v1/listenKey");}
HttpResponse BinanceRest::close_listen_key(){return key_request("DELETE","/fapi/v1/listenKey");}
} // namespace bem
