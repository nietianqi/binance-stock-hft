#include "bem/net.hpp"
#include "bem/json.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cwchar>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace bem {
namespace {
constexpr std::size_t kMaxResponse=16*1024*1024;
constexpr std::size_t kMaxMessage=2*1024*1024;
using Clock=std::chrono::steady_clock;

// LIST_SUBSCRIPTIONS round trips on the stream connection itself.
class Heartbeat {
public:
    Heartbeat(const WebSocketOptions& options,WebSocketStats* stats)
        :options_(options),stats_(stats),next_(Clock::now()+options.heartbeat_interval) {}
    [[nodiscard]] bool enabled() const noexcept {return options_.heartbeat_interval.count()>0;}
    // The request to send now, or an empty string.
    std::string due(Clock::time_point now) {
        std::lock_guard lock(mutex_);
        if(!enabled() || outstanding_ || now<next_)return {};
        outstanding_=true;sent_=now;++id_;
        if(stats_)++stats_->heartbeats_sent;
        return R"({"method":"LIST_SUBSCRIPTIONS","id":)"+std::to_string(id_)+"}";
    }
    [[nodiscard]] bool expired(Clock::time_point now) {
        std::lock_guard lock(mutex_);
        return outstanding_ && now-sent_>options_.heartbeat_timeout;
    }
    // True when the message answers a request and must not reach the stream handler.
    bool consume_reply(std::string_view message,Clock::time_point now) {
        if(!json_member(message,"stream").empty())return false;
        const auto id=json_member(message,"id");
        if(id.empty())return false;
        std::int64_t rtt_ns=-1;
        {
            std::lock_guard lock(mutex_);
            if(!json_member(message,"error").empty()){
                if(stats_)++stats_->heartbeat_errors;
                throw std::runtime_error("WebSocket subscription heartbeat rejected");
            }
            if(outstanding_ && id==std::to_string(id_)){
                outstanding_=false;next_=now+options_.heartbeat_interval;
                rtt_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(now-sent_).count();
                if(stats_){++stats_->heartbeat_replies;stats_->heartbeat_rtt.observe(rtt_ns);}
            }
        }
        if(rtt_ns>=0 && options_.on_heartbeat)options_.on_heartbeat(rtt_ns);
        return true;
    }
private:
    WebSocketOptions options_;
    WebSocketStats* stats_;
    std::mutex mutex_;
    bool outstanding_{false};
    std::uint64_t id_{0};
    Clock::time_point sent_{},next_;
};
}
} // namespace bem

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>

namespace bem {
namespace {
struct Handle {
    HINTERNET h{};
    ~Handle(){if(h)WinHttpCloseHandle(h);}
    Handle()=default; explicit Handle(HINTERNET v):h(v){}
    Handle(const Handle&)=delete;Handle& operator=(const Handle&)=delete;
    Handle(Handle&& other) noexcept : h(other.h) { other.h=nullptr; }
    Handle& operator=(Handle&& other) noexcept {
        if(this!=&other){if(h)WinHttpCloseHandle(h);h=other.h;other.h=nullptr;}
        return *this;
    }
};
std::wstring wide(std::string_view s) {
    // Hosts and WS paths in this adapter are configured ASCII API literals.
    std::wstring r; r.reserve(s.size());
    for(unsigned char c:s){if(c<0x21 || c>0x7E)throw std::invalid_argument("non-ASCII endpoint");r.push_back(c);}
    return r;
}
std::wstring header_wide(std::string_view s) {
    std::wstring r;r.reserve(s.size());
    for(unsigned char c:s){if(c<0x20 || c>0x7e)throw std::invalid_argument("invalid HTTPS header");r.push_back(c);}
    return r;
}
Handle session(){
    Handle h(WinHttpOpen(L"bem-readonly/0.5",WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                         WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0));
    if(!h.h)throw std::runtime_error("WinHttpOpen failed");
    return h;
}
// One process-wide session for REST calls. Its connection pool keeps TLS connections alive
// between requests, so snapshots and clock samples cost one round trip instead of a new
// handshake; a clock sample's uncertainty is half that round trip.
HINTERNET rest_session(){
    static const Handle shared=session();
    return shared.h;
}
// WinHTTP applies no timeout to synchronous WebSocket receives. Closing the handle from
// another thread cancels a blocked receive, so stop and heartbeat loss abort through here.
// After an abort the reader never passes the handle to WinHTTP again; the only window is
// between its aborted() check and the call, where WinHTTP rejects the closed handle.
class WebSocketHandle {
public:
    explicit WebSocketHandle(HINTERNET h):h_(h){}
    ~WebSocketHandle(){std::lock_guard lock(mutex_);if(h_ && !aborted_.load())WinHttpCloseHandle(h_);}
    WebSocketHandle(const WebSocketHandle&)=delete;WebSocketHandle& operator=(const WebSocketHandle&)=delete;
    [[nodiscard]] HINTERNET get() const noexcept {return h_;}
    [[nodiscard]] bool aborted() const noexcept {return aborted_.load(std::memory_order_acquire);}
    void abort() noexcept {
        std::lock_guard lock(mutex_);
        if(h_ && !aborted_.exchange(true,std::memory_order_acq_rel))WinHttpCloseHandle(h_);
    }
    bool send(std::string& text) {
        std::lock_guard lock(mutex_);
        if(!h_ || aborted_.load())return false;
        return WinHttpWebSocketSend(h_,WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,text.data(),
                                    static_cast<DWORD>(text.size()))==NO_ERROR;
    }
    // Completes the close handshake after the server's close frame.
    void close_after_server() noexcept {
        std::lock_guard lock(mutex_);
        if(h_ && !aborted_.load())WinHttpWebSocketClose(h_,WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,nullptr,0);
    }
private:
    std::mutex mutex_;
    HINTERNET h_;
    std::atomic<bool> aborted_{false};
};
}
HttpResponse https_request(const HttpRequest& request){
    if(request.method!="GET" && request.method!="POST" && request.method!="PUT" && request.method!="DELETE")
        throw std::invalid_argument("unsupported HTTPS method");
    if(request.host.empty() || request.path.empty() || request.path[0]!='/' || request.body.size()>16384)
        throw std::invalid_argument("invalid HTTPS request");
    Handle c(WinHttpConnect(rest_session(),wide(request.host).c_str(),INTERNET_DEFAULT_HTTPS_PORT,0));
    if(!c.h)throw std::runtime_error("WinHttpConnect failed");
    Handle r(WinHttpOpenRequest(c.h,wide(request.method).c_str(),wide(request.path).c_str(),nullptr,
                                WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE));
    if(!r.h)throw std::runtime_error("WinHttpOpenRequest failed");
    WinHttpSetTimeouts(r.h,5000,5000,5000,10000);
    for(const auto& [name,value]:request.headers){
        if(name.empty() || name.find(':')!=std::string::npos)throw std::invalid_argument("invalid HTTPS header");
        const auto header=header_wide(name)+L": "+header_wide(value);
        if(!WinHttpAddRequestHeaders(r.h,header.c_str(),static_cast<DWORD>(header.size()),WINHTTP_ADDREQ_FLAG_ADD))
            throw std::runtime_error("WinHttpAddRequestHeaders failed");
    }
    if(!WinHttpSendRequest(r.h,WINHTTP_NO_ADDITIONAL_HEADERS,0,
                           request.body.empty()?WINHTTP_NO_REQUEST_DATA:const_cast<char*>(request.body.data()),
                           static_cast<DWORD>(request.body.size()),static_cast<DWORD>(request.body.size()),0) ||
       !WinHttpReceiveResponse(r.h,nullptr))throw std::runtime_error("HTTPS request failed");
    DWORD status=0,size=sizeof(status);
    if(!WinHttpQueryHeaders(r.h,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX,&status,&size,WINHTTP_NO_HEADER_INDEX))
        throw std::runtime_error("HTTPS status unavailable");
    HttpResponse response;response.status=static_cast<int>(status);
    const auto number_header=[&](const wchar_t* name)->int{
        wchar_t value[32]{};DWORD bytes=sizeof(value);
        if(!WinHttpQueryHeaders(r.h,WINHTTP_QUERY_CUSTOM,name,value,&bytes,WINHTTP_NO_HEADER_INDEX))return -1;
        wchar_t* end=nullptr;const long parsed=std::wcstol(value,&end,10);
        return end!=value && *end==0 && parsed>=0 && parsed<=std::numeric_limits<int>::max()
            ?static_cast<int>(parsed):-1;
    };
    response.used_weight_1m=number_header(L"x-mbx-used-weight-1m");
    response.retry_after_seconds=number_header(L"Retry-After");
    std::array<char,32768> buf{};
    while(true){DWORD got=0;if(!WinHttpReadData(r.h,buf.data(),static_cast<DWORD>(buf.size()),&got))
            throw std::runtime_error("HTTPS read failed");
        if(!got)break;response.body.append(buf.data(),got);
        if(response.body.size()>kMaxResponse)throw std::runtime_error("HTTPS response too large");
    }
    return response;
}
std::string https_get(std::string_view host,std::string_view path){
    Handle c(WinHttpConnect(rest_session(),wide(host).c_str(),INTERNET_DEFAULT_HTTPS_PORT,0));
    if(!c.h)throw std::runtime_error("WinHttpConnect failed");
    Handle r(WinHttpOpenRequest(c.h,L"GET",wide(path).c_str(),nullptr,WINHTTP_NO_REFERER,
                                WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE));
    if(!r.h)throw std::runtime_error("WinHttpOpenRequest failed");
    WinHttpSetTimeouts(r.h,5000,5000,5000,10000);
    if(!WinHttpSendRequest(r.h,WINHTTP_NO_ADDITIONAL_HEADERS,0,WINHTTP_NO_REQUEST_DATA,0,0,0) ||
       !WinHttpReceiveResponse(r.h,nullptr))throw std::runtime_error("HTTPS request failed");
    DWORD status=0,size=sizeof(status);
    if(!WinHttpQueryHeaders(r.h,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX,&status,&size,WINHTTP_NO_HEADER_INDEX))
        throw std::runtime_error("HTTPS status unavailable");
    if(status!=200)throw std::runtime_error("HTTPS status "+std::to_string(status));
    std::string body;std::array<char,32768> buf{};
    while(true){DWORD got=0;if(!WinHttpReadData(r.h,buf.data(),static_cast<DWORD>(buf.size()),&got))
            throw std::runtime_error("HTTPS read failed");
        if(!got)break;body.append(buf.data(),got);
        if(body.size()>kMaxResponse)throw std::runtime_error("HTTPS response too large");
    }
    return body;
}
void websocket_read(std::string_view host,std::string_view path,std::stop_token stop,
                    const std::function<void(std::string_view)>& on_message,
                    const WebSocketOptions& options,WebSocketStats* stats){
    auto s=session();Handle c(WinHttpConnect(s.h,wide(host).c_str(),INTERNET_DEFAULT_HTTPS_PORT,0));
    if(!c.h)throw std::runtime_error("WinHttpConnect failed");
    Handle r(WinHttpOpenRequest(c.h,L"GET",wide(path).c_str(),nullptr,WINHTTP_NO_REFERER,
                                WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE));
    if(!r.h)throw std::runtime_error("WinHttpOpenRequest failed");
    // Covers connect and the upgrade response only; see WebSocketHandle.
    WinHttpSetTimeouts(r.h,5000,5000,5000,5000);
    if(!WinHttpSetOption(r.h,WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,nullptr,0) ||
       !WinHttpSendRequest(r.h,WINHTTP_NO_ADDITIONAL_HEADERS,0,WINHTTP_NO_REQUEST_DATA,0,0,0) ||
       !WinHttpReceiveResponse(r.h,nullptr))throw std::runtime_error("WebSocket upgrade request failed");
    WebSocketHandle ws(WinHttpWebSocketCompleteUpgrade(r.h,0));
    if(!ws.get())throw std::runtime_error("WebSocket upgrade failed");
    r=Handle{};
    if(options.on_connected)options.on_connected();
    Heartbeat heartbeat(options,stats);
    std::atomic<bool> heartbeat_lost{false};
    std::stop_callback abort_on_stop(stop,[&]{ws.abort();});
    std::jthread prober;
    if(heartbeat.enabled())
        prober=std::jthread([&](std::stop_token self){
            while(!self.stop_requested() && !ws.aborted()){
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                const auto now=Clock::now();
                if(heartbeat.expired(now)){heartbeat_lost=true;ws.abort();return;}
                if(auto request=heartbeat.due(now);!request.empty() && !ws.send(request)){ws.abort();return;}
            }
        });
    std::array<char,65536> buf{};std::string message;message.reserve(65536);
    DWORD failure=NO_ERROR;bool server_closed=false;
    while(!ws.aborted()){
        DWORD got=0;WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        const auto err=WinHttpWebSocketReceive(ws.get(),buf.data(),static_cast<DWORD>(buf.size()),&got,&type);
        if(err!=NO_ERROR){failure=err;break;}
        if(type==WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE){server_closed=true;break;}
        if(type!=WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE &&
           type!=WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE)throw std::runtime_error("unexpected WebSocket frame");
        if(message.size()+got>kMaxMessage)throw std::runtime_error("WebSocket message too large");
        message.append(buf.data(),got);
        if(type==WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE){
            if(!heartbeat.consume_reply(message,Clock::now())){
                if(stats)++stats->messages;
                on_message(message);
            }
            message.clear();
        }
    }
    prober.request_stop();
    if(prober.joinable())prober.join();
    if(stop.stop_requested())return;
    if(heartbeat_lost)throw std::runtime_error("WebSocket heartbeat timeout");
    if(server_closed){ws.close_after_server();throw std::runtime_error("WebSocket closed by server");}
    throw std::runtime_error("WebSocket receive failed: error "+std::to_string(failure));
}
} // namespace bem

#else
#include <arpa/inet.h>
#include <curl/curl.h>
#include <netdb.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <memory>
#include <vector>

namespace bem {
namespace {
size_t append_curl(char* ptr,size_t size,size_t count,void* opaque){
    auto& out=*static_cast<std::string*>(opaque);const auto n=size*count;
    if(out.size()+n>kMaxResponse)return 0;
    out.append(ptr,n);return n;
}
size_t read_curl_header(char* ptr,size_t size,size_t count,void* opaque){
    const auto n=size*count;
    std::string_view line(ptr,n);
    const auto parse=[&](std::string_view name,int& target){
        if(line.size()<name.size())return;
        for(std::size_t i=0;i<name.size();++i)
            if(std::tolower(static_cast<unsigned char>(line[i]))!=name[i])return;
        line.remove_prefix(name.size());
        while(!line.empty()&&line.front()==' ')line.remove_prefix(1);
        int value=-1;
        const auto result=std::from_chars(line.data(),line.data()+line.size(),value);
        if(result.ec==std::errc{}&&value>=0)target=value;
    };
    auto& response=*static_cast<HttpResponse*>(opaque);
    parse("x-mbx-used-weight-1m:",response.used_weight_1m);
    parse("retry-after:",response.retry_after_seconds);
    return n;
}
struct Socket {int fd{-1};~Socket(){if(fd>=0)::close(fd);}};
struct Tls {
    SSL_CTX* ctx{};SSL* ssl{};
    ~Tls(){if(ssl)SSL_free(ssl);if(ctx)SSL_CTX_free(ctx);}
};
void ignore_sigpipe(){
    // A TLS write to a peer-closed socket must fail with EPIPE, not kill the process.
    static std::once_flag once;
    std::call_once(once,[]{std::signal(SIGPIPE,SIG_IGN);});
}
void write_all(SSL* ssl,const void* data,std::size_t n){
    auto p=static_cast<const char*>(data);
    while(n){const auto k=SSL_write(ssl,p,static_cast<int>(std::min<std::size_t>(n,16384)));
        if(k<=0)throw std::runtime_error("TLS write failed");p+=k;n-=static_cast<std::size_t>(k);}
}
// Reads exactly n bytes. Every socket receive timeout calls idle(), which sends due
// heartbeats; returns false once idle() reports that stop was requested.
template<class Idle> bool read_all(SSL* ssl,void* data,std::size_t n,Idle& idle){
    auto p=static_cast<char*>(data);
    while(n){
        const auto k=SSL_read(ssl,p,static_cast<int>(std::min<std::size_t>(n,16384)));
        if(k>0){p+=k;n-=static_cast<std::size_t>(k);continue;}
        const auto e=SSL_get_error(ssl,k);
        if(e==SSL_ERROR_WANT_READ || e==SSL_ERROR_WANT_WRITE ||
           (e==SSL_ERROR_SYSCALL && (errno==EAGAIN || errno==EWOULDBLOCK))){
            if(!idle())return false;
            continue;
        }
        throw std::runtime_error("TLS read failed");
    }
    return true;
}
// Masked client frame; control frames and heartbeat requests fit in 125 bytes.
void send_frame(SSL* ssl,unsigned char opcode,std::string_view data){
    if(data.size()>125)throw std::invalid_argument("WebSocket frame too large");
    std::array<unsigned char,6> head{static_cast<unsigned char>(0x80|opcode),
                                     static_cast<unsigned char>(0x80|data.size()),0,0,0,0};
    if(RAND_bytes(head.data()+2,4)!=1)throw std::runtime_error("random mask failed");
    std::string frame(reinterpret_cast<const char*>(head.data()),head.size());
    for(std::size_t i=0;i<data.size();++i)frame.push_back(static_cast<char>(data[i]^head[2+i%4]));
    write_all(ssl,frame.data(),frame.size());
}
std::string lowercase(std::string s){
    for(auto& c:s)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
}
// Reused easy handles keep their TLS connections alive between REST calls (snapshots,
// clock samples); curl_easy_reset clears options but keeps the connection cache.
class CurlPool {
public:
    ~CurlPool(){for(auto* h:idle_)curl_easy_cleanup(h);}
    CURL* take(){
        std::lock_guard lock(mutex_);
        if(idle_.empty())return curl_easy_init();
        auto* h=idle_.back();idle_.pop_back();curl_easy_reset(h);
        return h;
    }
    void give(CURL* h){std::lock_guard lock(mutex_);idle_.push_back(h);}
private:
    std::mutex mutex_;
    std::vector<CURL*> idle_;
};
HttpResponse https_request(const HttpRequest& request){
    if(request.method!="GET" && request.method!="POST" && request.method!="PUT" && request.method!="DELETE")
        throw std::invalid_argument("unsupported HTTPS method");
    if(request.host.empty() || request.path.empty() || request.path[0]!='/' || request.body.size()>16384)
        throw std::invalid_argument("invalid HTTPS request");
    static std::once_flag global;
    std::call_once(global,[]{if(curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK)throw std::runtime_error("curl init failed");});
    static CurlPool pool;
    std::unique_ptr<CURL,std::function<void(CURL*)>> handle(pool.take(),[](CURL* h){pool.give(h);});
    CURL* curl=handle.get();if(!curl)throw std::runtime_error("curl init failed");
    std::string url="https://"+request.host+request.path;
    HttpResponse response;
    curl_easy_setopt(curl,CURLOPT_URL,url.c_str());
    curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,append_curl);
    curl_easy_setopt(curl,CURLOPT_WRITEDATA,&response.body);
    curl_easy_setopt(curl,CURLOPT_HEADERFUNCTION,read_curl_header);
    curl_easy_setopt(curl,CURLOPT_HEADERDATA,&response);
    curl_easy_setopt(curl,CURLOPT_TIMEOUT,10L);
    curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(curl,CURLOPT_FOLLOWLOCATION,0L);
    curl_easy_setopt(curl,CURLOPT_SSL_VERIFYPEER,1L);
    curl_easy_setopt(curl,CURLOPT_SSL_VERIFYHOST,2L);
    if(request.method=="POST")curl_easy_setopt(curl,CURLOPT_POST,1L);
    else if(request.method!="GET")curl_easy_setopt(curl,CURLOPT_CUSTOMREQUEST,request.method.c_str());
    if(!request.body.empty()){
        curl_easy_setopt(curl,CURLOPT_POSTFIELDS,request.body.data());
        curl_easy_setopt(curl,CURLOPT_POSTFIELDSIZE,static_cast<long>(request.body.size()));
    }
    curl_slist* headers=nullptr;
    for(const auto& [name,value]:request.headers){
        if(name.empty() || name.find(':')!=std::string::npos ||
           std::any_of(name.begin(),name.end(),[](unsigned char c){return c<0x21 || c>0x7e;}) ||
           std::any_of(value.begin(),value.end(),[](unsigned char c){return c<0x20 || c>0x7e;})){
            curl_slist_free_all(headers);throw std::invalid_argument("invalid HTTPS header");
        }
        auto* next=curl_slist_append(headers,(name+": "+value).c_str());
        if(!next){curl_slist_free_all(headers);throw std::runtime_error("HTTPS header allocation failed");}
        headers=next;
    }
    std::unique_ptr<curl_slist,decltype(&curl_slist_free_all)> owned(headers,curl_slist_free_all);
    if(headers)curl_easy_setopt(curl,CURLOPT_HTTPHEADER,headers);
    const auto result=curl_easy_perform(curl);long status=0;curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    if(result!=CURLE_OK)throw std::runtime_error("HTTPS request failed");
    response.status=static_cast<int>(status);
    return response;
}
std::string https_get(std::string_view host,std::string_view path){
    static std::once_flag global;
    std::call_once(global,[]{if(curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK)throw std::runtime_error("curl init failed");});
    static CurlPool pool;
    std::unique_ptr<CURL,std::function<void(CURL*)>> handle(pool.take(),[](CURL* h){pool.give(h);});
    CURL* curl=handle.get();if(!curl)throw std::runtime_error("curl init failed");
    std::string url="https://"+std::string(host)+std::string(path),body;
    curl_easy_setopt(curl,CURLOPT_URL,url.c_str());
    curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,append_curl);
    curl_easy_setopt(curl,CURLOPT_WRITEDATA,&body);
    curl_easy_setopt(curl,CURLOPT_TIMEOUT,10L);
    curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(curl,CURLOPT_FOLLOWLOCATION,0L);
    curl_easy_setopt(curl,CURLOPT_SSL_VERIFYPEER,1L);
    curl_easy_setopt(curl,CURLOPT_SSL_VERIFYHOST,2L);
    const auto result=curl_easy_perform(curl);long status=0;curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    if(result!=CURLE_OK)throw std::runtime_error("HTTPS request failed");
    if(status!=200)throw std::runtime_error("HTTPS status "+std::to_string(status));
    return body;
}
void websocket_read(std::string_view host,std::string_view path,std::stop_token stop,
                    const std::function<void(std::string_view)>& on_message,
                    const WebSocketOptions& options,WebSocketStats* stats){
    ignore_sigpipe();
    const std::string host_s(host),path_s(path);
    addrinfo hints{};hints.ai_socktype=SOCK_STREAM;hints.ai_family=AF_UNSPEC;
    addrinfo* raw{};if(getaddrinfo(host_s.c_str(),"443",&hints,&raw)!=0)throw std::runtime_error("DNS failed");
    std::unique_ptr<addrinfo,decltype(&freeaddrinfo)> addresses(raw,freeaddrinfo);
    // Linux applies SO_SNDTIMEO to connect(); SO_RCVTIMEO bounds each blocking read.
    const timeval setup_timeout{5,0},idle_timeout{0,200'000};
    Socket sock;
    for(auto* a=raw;a;a=a->ai_next){sock.fd=::socket(a->ai_family,a->ai_socktype,a->ai_protocol);
        if(sock.fd<0)continue;
        setsockopt(sock.fd,SOL_SOCKET,SO_SNDTIMEO,&setup_timeout,sizeof(setup_timeout));
        setsockopt(sock.fd,SOL_SOCKET,SO_RCVTIMEO,&setup_timeout,sizeof(setup_timeout));
        if(::connect(sock.fd,a->ai_addr,a->ai_addrlen)==0)break;
        ::close(sock.fd);sock.fd=-1;}
    if(sock.fd<0)throw std::runtime_error("TCP connect failed");
    Tls tls;tls.ctx=SSL_CTX_new(TLS_client_method());if(!tls.ctx)throw std::runtime_error("TLS init failed");
    SSL_CTX_set_verify(tls.ctx,SSL_VERIFY_PEER,nullptr);
    if(SSL_CTX_set_default_verify_paths(tls.ctx)!=1)throw std::runtime_error("TLS CA paths failed");
    tls.ssl=SSL_new(tls.ctx);if(!tls.ssl || SSL_set_fd(tls.ssl,sock.fd)!=1 ||
       SSL_set_tlsext_host_name(tls.ssl,host_s.c_str())!=1 ||
       SSL_set1_host(tls.ssl,host_s.c_str())!=1 || SSL_connect(tls.ssl)!=1)
        throw std::runtime_error("TLS handshake failed");
    std::array<unsigned char,16> nonce{};
    if(RAND_bytes(nonce.data(),static_cast<int>(nonce.size()))!=1)throw std::runtime_error("random key failed");
    std::array<unsigned char,32> encoded{};EVP_EncodeBlock(encoded.data(),nonce.data(),static_cast<int>(nonce.size()));
    const std::string key(reinterpret_cast<char*>(encoded.data()),24);
    const std::string request="GET "+path_s+" HTTP/1.1\r\nHost: "+host_s+
        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: "+key+"\r\n\r\n";
    write_all(tls.ssl,request.data(),request.size());
    const auto upgrade_deadline=Clock::now()+std::chrono::seconds(10);
    auto upgrade_idle=[&]{
        if(stop.stop_requested())return false;
        if(Clock::now()>upgrade_deadline)throw std::runtime_error("WebSocket upgrade timed out");
        return true;
    };
    std::string response;char ch;
    while(response.find("\r\n\r\n")==std::string::npos){
        if(response.size()>16384)throw std::runtime_error("WebSocket response too large");
        if(!read_all(tls.ssl,&ch,1,upgrade_idle))return;
        response.push_back(ch);
    }
    if(response.rfind("HTTP/1.1 101",0)!=0)throw std::runtime_error("WebSocket upgrade rejected");
    std::string accept_input=key+"258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char sha[SHA_DIGEST_LENGTH];SHA1(reinterpret_cast<const unsigned char*>(accept_input.data()),accept_input.size(),sha);
    std::array<unsigned char,32> expected{};EVP_EncodeBlock(expected.data(),sha,SHA_DIGEST_LENGTH);
    // Header names are case-insensitive; the accept value is not.
    constexpr std::string_view accept_name="\r\nsec-websocket-accept:";
    const auto at=lowercase(response).find(accept_name);
    if(at==std::string::npos)throw std::runtime_error("WebSocket accept missing");
    auto value_begin=response.find_first_not_of(' ',at+accept_name.size());
    const auto value=response.substr(value_begin,response.find("\r\n",value_begin)-value_begin);
    if(value!=std::string(reinterpret_cast<char*>(expected.data()),28))
        throw std::runtime_error("WebSocket accept mismatch");
    if(options.on_connected)options.on_connected();
    setsockopt(sock.fd,SOL_SOCKET,SO_RCVTIMEO,&idle_timeout,sizeof(idle_timeout));
    Heartbeat heartbeat(options,stats);
    auto idle=[&]{
        if(stop.stop_requested())return false;
        const auto now=Clock::now();
        if(heartbeat.expired(now))throw std::runtime_error("WebSocket heartbeat timeout");
        if(auto request=heartbeat.due(now);!request.empty())send_frame(tls.ssl,0x1,request);
        return true;
    };
    std::string message;message.reserve(65536);bool fragment=false;
    while(true){
        unsigned char head[2];if(!read_all(tls.ssl,head,2,idle))return;
        const bool fin=(head[0]&0x80)!=0;const unsigned opcode=head[0]&0x0F;
        if(head[1]&0x80)throw std::runtime_error("masked server frame");
        std::uint64_t length=head[1]&0x7F;
        if(length==126){unsigned char b[2];if(!read_all(tls.ssl,b,2,idle))return;length=(b[0]<<8)|b[1];}
        if(length==127){unsigned char b[8];if(!read_all(tls.ssl,b,8,idle))return;length=0;for(auto v:b)length=(length<<8)|v;}
        if(length>kMaxMessage || message.size()+length>kMaxMessage)
            throw std::runtime_error("WebSocket message too large");
        std::string payload(length,'\0');if(length && !read_all(tls.ssl,payload.data(),length,idle))return;
        if(opcode==8)throw std::runtime_error("WebSocket closed by server");
        if(opcode==9){send_frame(tls.ssl,0xA,payload);continue;}
        if(opcode==10)continue;
        if(opcode==1){if(fragment)throw std::runtime_error("nested WS fragment");message=std::move(payload);fragment=!fin;}
        else if(opcode==0){if(!fragment)throw std::runtime_error("orphan WS fragment");message+=payload;fragment=!fin;}
        else throw std::runtime_error("unsupported WS opcode");
        if(fin){
            if(!heartbeat.consume_reply(message,Clock::now())){
                if(stats)++stats->messages;
                on_message(message);
            }
            message.clear();
            if(!idle())return;
        }
    }
}
} // namespace bem
#endif
