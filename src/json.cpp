#include "bem/json.hpp"
#include <charconv>
#include <stdexcept>

namespace bem {
namespace {
struct Cursor {
    std::string_view s;
    std::size_t i{0};
    void ws() { while (i < s.size() && (s[i]==' ' || s[i]=='\r' || s[i]=='\n' || s[i]=='\t')) ++i; }
    void expect(char c) { ws(); if (i == s.size() || s[i++] != c) throw std::invalid_argument("invalid JSON syntax"); }
    bool take(char c) { ws(); if (i < s.size() && s[i] == c) { ++i; return true; } return false; }
    std::string_view string() {
        ws(); if (i == s.size() || s[i++] != '"') throw std::invalid_argument("expected JSON string");
        const auto start = i;
        while (i < s.size()) {
            if (s[i] == '"') return s.substr(start, i++ - start);
            if (static_cast<unsigned char>(s[i]) < 0x20) throw std::invalid_argument("invalid JSON string");
            if (s[i++] == '\\') {
                if (i == s.size()) throw std::invalid_argument("invalid JSON escape");
                ++i;
            }
        }
        throw std::invalid_argument("unterminated JSON string");
    }
    void skip(unsigned depth = 0) {
        if (depth > 32) throw std::invalid_argument("JSON nesting too deep");
        ws(); if (i == s.size()) throw std::invalid_argument("missing JSON value");
        if (s[i] == '"') { (void)string(); return; }
        if (take('{')) {
            if (take('}')) return;
            do { (void)string(); expect(':'); skip(depth+1); } while (take(','));
            expect('}'); return;
        }
        if (take('[')) {
            if (take(']')) return;
            do { skip(depth+1); } while (take(','));
            expect(']'); return;
        }
        while (i < s.size() && s[i]!=',' && s[i]!=']' && s[i]!='}' && s[i]!=' ' &&
               s[i]!='\r' && s[i]!='\n' && s[i]!='\t') ++i;
    }
    std::string_view slice() {
        ws(); const auto start = i; skip(); return s.substr(start, i-start);
    }
};
std::string_view required(std::string_view o, std::string_view name) {
    auto x = json_member(o,name);
    if (x.empty()) throw std::invalid_argument("missing Binance JSON field: " + std::string(name));
    return x;
}
std::string_view data_object(std::string_view raw) {
    auto inner=json_member(raw,"data");
    return inner.empty()? raw:inner;
}
std::vector<Level> levels(std::string_view array, const Grid& grid) {
    Cursor c{array}; c.expect('['); std::vector<Level> out;
    if (!c.take(']')) {
        do {
            c.expect('[');
            auto price=json_string(c.slice()); c.expect(',');
            auto qty=json_string(c.slice());
            // Futures depth levels have exactly two fields.
            c.expect(']');
            out.push_back({grid.price_ticks(price),grid.qty_steps(qty)});
            if (out.size() > 8192) throw std::invalid_argument("too many depth levels");
        } while (c.take(','));
        c.expect(']');
    }
    c.ws(); if (c.i != array.size()) throw std::invalid_argument("trailing depth array data");
    return out;
}
void check_symbol(std::string_view o, std::string_view expected) {
    if (json_string(required(o,"s")) != expected) throw std::invalid_argument("symbol mismatch");
}
template<class F> void for_each_string(std::string_view array, F&& f) {
    Cursor c{array}; c.expect('[');
    if (c.take(']')) return;
    do { f(json_string(c.slice())); } while (c.take(','));
    c.expect(']');
}
} // namespace

std::string_view json_member(std::string_view object, std::string_view name) {
    Cursor c{object}; c.expect('{');
    if (c.take('}')) return {};
    do {
        const auto key=c.string(); c.expect(':');
        const auto value=c.slice();
        if (key == name) return value;
    } while (c.take(','));
    c.expect('}'); c.ws();
    if (c.i != object.size()) throw std::invalid_argument("trailing JSON object data");
    return {};
}
std::string_view json_string(std::string_view token) {
    Cursor c{token}; auto s=c.string(); c.ws();
    if (c.i != token.size()) throw std::invalid_argument("trailing JSON string data");
    return s;
}
std::uint64_t json_u64(std::string_view token) {
    if (token.empty() || token.front()=='-') throw std::invalid_argument("negative or empty unsigned integer");
    std::uint64_t out{}; auto [p,e]=std::from_chars(token.data(),token.data()+token.size(),out);
    if (e!=std::errc{} || p!=token.data()+token.size()) throw std::invalid_argument("invalid unsigned integer");
    return out;
}
std::int64_t json_i64(std::string_view token) {
    std::int64_t out{}; auto [p,e]=std::from_chars(token.data(),token.data()+token.size(),out);
    if (e!=std::errc{} || p!=token.data()+token.size()) throw std::invalid_argument("invalid signed integer");
    return out;
}
bool json_bool(std::string_view token) {
    if (token=="true") return true; if (token=="false") return false;
    throw std::invalid_argument("invalid JSON boolean");
}
std::vector<std::string> json_string_array(std::string_view token) {
    Cursor c{token}; c.expect('[');
    std::vector<std::string> out;
    if (!c.take(']')) {
        do {
            if (out.size() >= 128) throw std::invalid_argument("JSON string array too large");
            out.emplace_back(json_string(c.slice()));
        } while (c.take(','));
        c.expect(']');
    }
    c.ws(); if (c.i != token.size()) throw std::invalid_argument("trailing JSON array data");
    return out;
}
std::vector<std::int64_t> json_i64_array(std::string_view token) {
    Cursor c{token}; c.expect('[');
    std::vector<std::int64_t> out;
    if (!c.take(']')) {
        do {
            if (out.size() >= 128) throw std::invalid_argument("JSON integer array too large");
            out.push_back(json_i64(c.slice()));
        } while (c.take(','));
        c.expect(']');
    }
    c.ws(); if (c.i != token.size()) throw std::invalid_argument("trailing JSON array data");
    return out;
}
std::vector<std::string_view> json_array_elements(std::string_view token,std::size_t max_elements){
    Cursor c{token};c.expect('[');
    std::vector<std::string_view> out;
    if(!c.take(']')){
        do{
            if(out.size()>=max_elements)throw std::invalid_argument("JSON array too large");
            out.push_back(c.slice());
        }while(c.take(','));
        c.expect(']');
    }
    c.ws();if(c.i!=token.size())throw std::invalid_argument("trailing JSON array data");
    return out;
}

InstrumentRules parse_instrument_rules(std::string_view json, std::string_view expected_symbol) {
    Cursor c{required(json,"symbols")}; c.expect('[');
    if (c.take(']')) throw std::invalid_argument("symbol not present in exchangeInfo");
    do {
        auto symbol=c.slice();
        if (json_string(required(symbol,"symbol")) != expected_symbol) continue;
        auto status=json_member(symbol,"status");
        if (status.empty()) status=json_member(symbol,"contractStatus");
        if (status.empty() || json_string(status)!="TRADING") throw std::invalid_argument("symbol not TRADING");
        auto kind=json_member(symbol,"contractType");
        if (kind.empty() || json_string(kind)!="TRADIFI_PERPETUAL")
            throw std::invalid_argument("symbol is not a TradFi perpetual");
        InstrumentRules r; r.symbol=std::string(expected_symbol);
        if (auto types=json_member(symbol,"orderTypes"); !types.empty())
            for_each_string(types,[&](std::string_view v){ if (v=="LIMIT") r.limit_order=true;
                if(v=="MARKET")r.market_order=true; });
        if (auto tifs=json_member(symbol,"timeInForce"); !tifs.empty())
            for_each_string(tifs,[&](std::string_view v){ if (v=="GTX") r.post_only_gtx=true; if (v=="IOC") r.ioc=true; });
        Cursor f{required(symbol,"filters")}; f.expect('[');
        if (!f.take(']')) {
            do {
                auto filter=f.slice(); auto type=json_string(required(filter,"filterType"));
                auto atoms=[&](std::string_view name){ return parse_atoms(json_string(required(filter,name))); };
                if (type=="PRICE_FILTER") {
                    r.grid.tick_atoms=atoms("tickSize");
                    if (!json_member(filter,"minPrice").empty()) r.min_price_atoms=atoms("minPrice");
                    if (!json_member(filter,"maxPrice").empty()) r.max_price_atoms=atoms("maxPrice");
                } else if (type=="LOT_SIZE") {
                    r.grid.step_atoms=atoms("stepSize"); r.grid.min_qty_atoms=atoms("minQty");
                    if (!json_member(filter,"maxQty").empty()) r.max_qty_atoms=atoms("maxQty");
                } else if (type=="MARKET_LOT_SIZE") {
                    r.market_step_atoms=atoms("stepSize"); r.market_min_qty_atoms=atoms("minQty");
                    r.market_max_qty_atoms=atoms("maxQty");
                } else if (type=="MIN_NOTIONAL") {
                    auto n=json_member(filter,"notional");
                    if (n.empty()) n=json_member(filter,"minNotional");
                    if (!n.empty()) r.grid.min_notional_atoms=parse_atoms(json_string(n));
                } else if (type=="PERCENT_PRICE") {
                    r.percent_up_atoms=atoms("multiplierUp"); r.percent_down_atoms=atoms("multiplierDown");
                } else if (type=="MAX_NUM_ORDERS") {
                    r.max_num_orders=json_i64(required(filter,"limit"));
                } else if (type=="POSITION_RISK_CONTROL") {
                    r.position_control_side=std::string(json_string(required(filter,"positionControlSide")));
                } else {
                    r.unknown_filters.emplace_back(type);
                }
            } while (f.take(','));
            f.expect(']');
        }
        r.grid.validate();
        if (r.min_price_atoms<0 || r.max_price_atoms<0 || r.max_qty_atoms<0 || r.percent_up_atoms<0 ||
            r.percent_down_atoms<0 || r.max_num_orders<0 ||
            (r.max_price_atoms>0 && r.min_price_atoms>r.max_price_atoms) ||
            (r.max_qty_atoms>0 && r.grid.min_qty_atoms>r.max_qty_atoms))
            throw std::invalid_argument("inconsistent exchange filters");
        return r;
    } while (c.take(','));
    c.expect(']'); throw std::invalid_argument("symbol not present in exchangeInfo");
}
Grid parse_exchange_grid(std::string_view json, std::string_view expected_symbol) {
    return parse_instrument_rules(json,expected_symbol).grid;
}

DepthSnapshot parse_depth_snapshot(std::string_view json, const Grid& grid) {
    DepthSnapshot s;
    s.last_update_id=json_u64(required(json,"lastUpdateId"));
    s.bids=levels(required(json,"bids"),grid);
    s.asks=levels(required(json,"asks"),grid);
    return s;
}
DepthDelta parse_depth_delta(std::string_view raw, std::string_view expected_symbol,
                             const Grid& grid, std::int64_t receive_mono_ns) {
    auto json=data_object(raw); check_symbol(json,expected_symbol);
    DepthDelta d;
    d.first=json_u64(required(json,"U")); d.last=json_u64(required(json,"u"));
    d.previous=json_u64(required(json,"pu"));
    d.exchange_time_ms=json_i64(required(json,"E")); d.receive_mono_ns=receive_mono_ns;
    d.bids=levels(required(json,"b"),grid); d.asks=levels(required(json,"a"),grid);
    return d;
}
BookTicker parse_book_ticker(std::string_view raw, std::string_view expected_symbol,
                              const Grid& grid, std::int64_t receive_mono_ns) {
    auto json=data_object(raw); check_symbol(json,expected_symbol);
    BookTicker b;
    b.bid_ticks=grid.price_ticks(json_string(required(json,"b")));
    b.ask_ticks=grid.price_ticks(json_string(required(json,"a")));
    b.bid_steps=grid.qty_steps(json_string(required(json,"B")));
    b.ask_steps=grid.qty_steps(json_string(required(json,"A")));
    b.exchange_time_ms=json_i64(required(json,"E")); b.receive_mono_ns=receive_mono_ns;
    if (auto u=json_member(json,"u"); !u.empty()) b.update_id=json_u64(u);
    if (b.bid_ticks>=b.ask_ticks) throw std::invalid_argument("crossed bookTicker");
    return b;
}
AggTrade parse_agg_trade(std::string_view raw, std::string_view expected_symbol,
                         const Grid& grid, std::int64_t receive_mono_ns) {
    auto json=data_object(raw); check_symbol(json,expected_symbol);
    AggTrade t;
    t.id=json_u64(required(json,"a"));
    t.price_ticks=grid.price_ticks(json_string(required(json,"p")));
    t.qty_steps=grid.qty_steps(json_string(required(json,"q")));
    t.normal_qty_steps=t.qty_steps;
    if (auto nq=json_member(json,"nq"); !nq.empty()) t.normal_qty_steps=grid.qty_steps(json_string(nq));
    t.exchange_time_ms=json_i64(required(json,"T")); t.receive_mono_ns=receive_mono_ns;
    t.event_time_ms=t.exchange_time_ms;
    if (auto e=json_member(json,"E"); !e.empty()) t.event_time_ms=json_i64(e);
    t.buyer_is_maker=json_bool(required(json,"m"));
    if(t.id==0 || t.qty_steps<=0 || t.normal_qty_steps>t.qty_steps || t.exchange_time_ms<=0 || t.receive_mono_ns<=0)
        throw std::invalid_argument("invalid aggregate trade");
    return t;
}
MarkPrice parse_mark_price(std::string_view raw, std::string_view expected_symbol,
                           std::int64_t receive_mono_ns) {
    auto json=data_object(raw);check_symbol(json,expected_symbol);
    MarkPrice m;
    m.mark_atoms=parse_atoms(json_string(required(json,"p")));
    m.index_atoms=parse_atoms(json_string(required(json,"i")));
    m.funding_rate_atoms=parse_atoms(json_string(required(json,"r")));
    m.exchange_time_ms=json_i64(required(json,"E"));
    m.next_funding_utc_ms=json_i64(required(json,"T"));
    m.receive_mono_ns=receive_mono_ns;
    if(m.mark_atoms<=0 || m.index_atoms<=0 || m.exchange_time_ms<=0 ||
       m.next_funding_utc_ms<=0 || m.receive_mono_ns<=0)
        throw std::invalid_argument("invalid mark price event");
    return m;
}
} // namespace bem
