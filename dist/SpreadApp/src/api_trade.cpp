#include "api_trade.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

#include "api_keys.h"
#include "crypto.h"
#include "json.h"
#include "net.h"
#include "ui.h"

namespace {

// ---------------------------------------------------------------- мелочи
std::string Num(double v) {
    char b[64];
    if (std::fabs(v) >= 1e12 || (v != 0 && std::fabs(v) < 1e-9))
        snprintf(b, sizeof b, "%.12g", v);
    else
        snprintf(b, sizeof b, "%.10f", v);
    std::string s = b;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

std::string Iso8601Ms() {
    SYSTEMTIME st;
    GetSystemTime(&st);
    char b[40];
    snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds);
    return b;
}

// Ошибка из JSON-ответа биржи, если он есть; иначе fallback.
std::string JsonMsg(const std::string& raw, const std::string& fallback) {
    json::Value v;
    if (!raw.empty() && json::Parse(raw, v)) {
        for (const char* k : {"msg", "retMsg", "message", "label", "error"}) {
            std::string s = v[k].str();
            if (!s.empty()) return s;
        }
        const auto& d = v["data"];
        if (d.isArray() && d.at(0).isObject()) {
            std::string s = d.at(0)["sMsg"].str();
            if (!s.empty()) return s;
        }
    }
    return fallback;
}

// ---------------------------------------------------------------- инструменты и лоты
struct Lot {
    double step = 0;         // шаг количества в монетах
    double minQty = 0;       // минимум в монетах
    double minNotional = 0;  // минимум в USDT
    double contract = 0;     // размер контракта в монетах (фьючерсы)
    bool ok = false;
};

std::mutex g_lotMx;
std::map<std::string, Lot> g_lots;

std::string LotKey(int ex, bool spot, const std::string& base) {
    return std::to_string(ex) + (spot ? "s" : "f") + base;
}

std::string Sym(int ex, bool spot, const std::string& base) {
    switch (ex) {
        case EX_BINGX:
        case EX_OKX: return base + "-USDT";
        case EX_GATE: return base + "_USDT";
        case EX_MEXC: return base + (spot ? "USDT" : "_USDT");
        default: return base + "USDT";
    }
}

// Публичные метаданные инструмента: шаг, минимум, размер контракта. Кешируется в памяти.
bool LoadLot(int ex, bool spot, const std::string& base, Lot& out) {
    std::string err;
    json::Value v;
    const std::string sym = Sym(ex, spot, base);
    if (ex == EX_BINANCE) {
        std::string url = spot ? "https://api.binance.com/api/v3/exchangeInfo?symbol=" + sym
                               : "https://fapi.binance.com/fapi/v1/exchangeInfo";
        std::string raw = HttpGet(url, err);
        if (!raw.empty() && json::Parse(raw, v)) {
            const json::Value* s = nullptr;
            const auto& arr = v["symbols"];
            for (const auto& it : arr.items)
                if (it["symbol"].str() == sym) s = &it;
            if (s) {
                for (const auto& f : (*s)["filters"].items) {
                    std::string type = f["filterType"].str();
                    if (type == "LOT_SIZE" || type == "MARKET_LOT_SIZE") {
                        double step = f["stepSize"].num();
                        if (step > 0) out.step = step;
                        double mn = f["minQty"].num();
                        if (mn > 0) out.minQty = mn;
                    } else if (type == "NOTIONAL" || type == "MIN_NOTIONAL") {
                        double mn = f["minNotional"].num();
                        if (mn > 0) out.minNotional = mn;
                    }
                }
            }
        }
    } else if (ex == EX_BYBIT) {
        std::string url = "https://api.bybit.com/v5/market/instruments-info?category=" +
                          std::string(spot ? "spot" : "linear") + "&symbol=" + sym;
        std::string raw = HttpGet(url, err);
        if (!raw.empty() && json::Parse(raw, v)) {
            const auto& it = v["result"]["list"].at(0);
            out.step = it["lotSizeFilter"]["qtyStep"].num();
            if (out.step <= 0) out.step = it["lotSizeFilter"]["basePrecision"].num();
            out.minQty = it["lotSizeFilter"]["minOrderQty"].num();
            if (out.minQty <= 0) out.minQty = out.step;
        }
    } else if (ex == EX_BINGX && spot) {
        // у BingX спота отдельного запроса к инструменту нет — округляем до 1e-8
        out.step = 1e-8;
        out.ok = true;
        return true;
    } else if (ex == EX_BINGX) {
        std::string raw = HttpGet("https://open-api.bingx.com/openApi/swap/v2/quote/contracts", err);
        if (!raw.empty() && json::Parse(raw, v)) {
            for (const auto& c : v["data"].items) {
                if (c["symbol"].str() != sym) continue;
                int prec = c["quantityPrecision"].i64(8);
                out.step = std::pow(10.0, -std::max(0, prec));
                out.minQty = c["tradeMinQuantity"].num();
                if (out.step <= 0) out.step = 1e-8;
            }
        }
    } else if (ex == EX_GATE) {
        std::string url = spot ? "https://api.gateio.ws/api/v4/spot/currency_pairs/" + sym
                               : "https://api.gateio.ws/api/v4/futures/usdt/contracts/" + sym;
        std::string raw = HttpGet(url, err);
        if (!raw.empty() && json::Parse(raw, v)) {
            if (spot) {
                int prec = (int)v["amount_precision"].i64(8);
                out.step = std::pow(10.0, -std::max(0, std::min(12, prec)));
                out.minQty = v["min_base_amount"].num();
                out.minNotional = v["min_quote_amount"].num();
            } else {
                out.contract = v["quanto_multiplier"].num();
                out.minQty = v["order_size_min"].num() * (out.contract > 0 ? out.contract : 1);
                out.step = (out.contract > 0 ? out.contract : 1);
            }
        }
    } else if (ex == EX_OKX) {
        std::string inst = sym + (spot ? "" : "-SWAP");
        std::string url = "https://www.okx.com/api/v5/public/instruments?instType=" +
                          std::string(spot ? "SPOT" : "SWAP") + "&instId=" + inst;
        std::string raw = HttpGet(url, err);
        if (!raw.empty() && json::Parse(raw, v)) {
            const auto& it = v["data"].at(0);
            out.contract = it["ctVal"].num();
            out.step = it["lotSz"].num();
            out.minQty = it["minSz"].num() * (spot ? 1 : (out.contract > 0 ? out.contract : 1));
            if (out.step <= 0) out.step = 1e-8;
        }
    } else if (ex == EX_MEXC) {
        std::string url = spot ? "https://api.mexc.com/api/v3/exchangeInfo?symbol=" + sym
                               : "https://contract.mexc.com/api/v1/contract/detail?symbol=" + sym;
        std::string raw = HttpGet(url, err);
        if (!raw.empty() && json::Parse(raw, v)) {
            if (spot) {
                const auto& s = v["symbols"].at(0);
                for (const auto& f : s["filters"].items) {
                    std::string type = f["filterType"].str();
                    if (type.find("LOT_SIZE") != std::string::npos) {
                        out.step = f["stepSize"].num();
                        out.minQty = f["minQty"].num();
                    } else if (type.find("NOTIONAL") != std::string::npos) {
                        out.minNotional = f["minNotional"].num();
                    }
                }
            } else {
                const auto& c = v["data"];
                out.contract = c["contractSize"].num();
                out.minQty = c["minVol"].num() * (out.contract > 0 ? out.contract : 1);
                out.step = (out.contract > 0 ? out.contract : 1);
            }
        }
    }
    out.ok = out.step > 0;
    return out.ok;
}

Lot GetLot(int ex, bool spot, const std::string& base) {
    std::string key = LotKey(ex, spot, base);
    {
        std::lock_guard<std::mutex> lk(g_lotMx);
        auto it = g_lots.find(key);
        if (it != g_lots.end()) return it->second;
    }
    Lot l;
    LoadLot(ex, spot, base, l);
    std::lock_guard<std::mutex> lk(g_lotMx);
    g_lots[key] = l;
    return l;
}

double StepDown(double v, double step) {
    if (!(step > 0)) return v;
    return std::floor(v / step + 1e-9) * step;
}

// Сколько контрактов соответствует qty монет (для фьючерсов с контрактами).
double InContracts(const Lot& l, double qty) {
    if (!(l.contract > 0)) return qty;
    return std::floor(qty / l.contract + 1e-9);
}

// ---------------------------------------------------------------- общие ответы
struct Raw {
    std::string body, err;
    int status = 0;
    bool netOk = false;
};

Raw Call(const wchar_t* method, const std::string& url, const std::string& headers, const std::string& body) {
    Raw r;
    std::string err;
    r.body = HttpSigned(method, url, headers, body, err, &r.status);
    r.err = err;
    r.netOk = !r.body.empty() || err.empty();
    if (!err.empty() && r.body.empty()) r.netOk = false;
    return r;
}

ApiOrderResult Fail(const std::string& raw, const std::string& err) {
    ApiOrderResult r;
    r.ok = false;
    r.raw = raw;
    r.err = JsonMsg(raw, err.empty() ? "биржа отклонила ордер" : err);
    return r;
}

// ---------------------------------------------------------------- Binance
ApiOrderResult BinanceOrder(const ApiOrder& o) {
    ApiCreds c = ApiLoadCreds(EX_BINANCE);
    if (!c.Set()) return Fail("", "ключи Binance не заданы");
    Lot l = GetLot(EX_BINANCE, o.spot, o.base);
    if (!l.ok) return Fail("", "не удалось получить параметры инструмента с Binance");
    double qty = StepDown(o.qty, l.step);
    if (l.minQty > 0 && qty < l.minQty) return Fail("", "объём меньше минимума биржи");
    std::string sym = Sym(EX_BINANCE, o.spot, o.base);
    std::string qs = "symbol=" + sym + "&side=" + (o.buy ? "BUY" : "SELL") + "&type=MARKET&quantity=" + Num(qty) +
                     "&timestamp=" + std::to_string(NowMs()) + "&recvWindow=5000";
    std::string sign = crypto::HmacSha256Hex(c.secret, qs);
    std::string host = o.spot ? "https://api.binance.com/api/v3" : "https://fapi.binance.com/fapi/v1";
    Raw r = Call(L"POST", host + "/order?" + qs + "&signature=" + sign, "X-MBX-APIKEY: " + c.key + "\r\n", "");
    json::Value v;
    if (!json::Parse(r.body, v)) return Fail(r.body, r.err);
    if (!v.has("orderId")) return Fail(r.body, r.err);
    ApiOrderResult res;
    res.ok = true;
    res.id = v["orderId"].str();
    res.status = v["status"].str();
    res.filledQty = v["executedQty"].num();
    res.avgPrice = v["avgPrice"].num();
    if (res.avgPrice <= 0 && res.filledQty > 0) {
        double quote = v["cummulativeQuoteQty"].num();
        if (quote > 0) res.avgPrice = quote / res.filledQty;
    }
    res.raw = r.body;
    return res;
}

// ---------------------------------------------------------------- Bybit
ApiOrderResult BybitOrder(const ApiOrder& o) {
    ApiCreds c = ApiLoadCreds(EX_BYBIT);
    if (!c.Set()) return Fail("", "ключи Bybit не заданы");
    Lot l = GetLot(EX_BYBIT, o.spot, o.base);
    if (!l.ok) return Fail("", "не удалось получить параметры инструмента с Bybit");
    double qty = StepDown(o.qty, l.step);
    if (l.minQty > 0 && qty < l.minQty) return Fail("", "объём меньше минимума биржи");
    std::string sym = Sym(EX_BYBIT, o.spot, o.base);
    std::string body = "{\"category\":\"" + std::string(o.spot ? "spot" : "linear") + "\",\"symbol\":\"" + sym +
                       "\",\"side\":\"" + (o.buy ? "Buy" : "Sell") + "\",\"orderType\":\"Market\",\"qty\":\"" +
                       Num(qty) + "\",\"timeInForce\":\"IOC\"}";
    std::string ts = std::to_string(NowMs()), recv = "5000";
    std::string sign = crypto::HmacSha256Hex(c.secret, ts + c.key + recv + body);
    std::string headers = "X-BAPI-API-KEY: " + c.key + "\r\nX-BAPI-TIMESTAMP: " + ts +
                          "\r\nX-BAPI-RECV-WINDOW: " + recv + "\r\nX-BAPI-SIGN: " + sign + "\r\n";
    Raw r = Call(L"POST", "https://api.bybit.com/v5/order/create", headers, body);
    json::Value v;
    if (!json::Parse(r.body, v)) return Fail(r.body, r.err);
    if (v["retCode"].i64(-1) != 0) return Fail(r.body, v["retMsg"].str());
    const auto& d = v["result"];
    ApiOrderResult res;
    res.ok = true;
    res.id = d["orderId"].str();
    res.status = d["orderStatus"].str();
    res.filledQty = qty;
    res.raw = r.body;
    return res;
}

// ---------------------------------------------------------------- BingX
ApiOrderResult BingXOrder(const ApiOrder& o) {
    ApiCreds c = ApiLoadCreds(EX_BINGX);
    if (!c.Set()) return Fail("", "ключи BingX не заданы");
    Lot l = GetLot(EX_BINGX, o.spot, o.base);
    if (!l.ok) return Fail("", "не удалось получить параметры инструмента с BingX");
    double qty = StepDown(o.qty, l.step);
    if (l.minQty > 0 && qty < l.minQty) return Fail("", "объём меньше минимума биржи");
    std::string sym = Sym(EX_BINGX, o.spot, o.base);
    std::string qs = "symbol=" + sym + "&side=" + (o.buy ? "BUY" : "SELL");
    if (!o.spot)
        qs += std::string("&positionSide=") + ((o.buy != o.close) ? "LONG" : "SHORT");
    qs += "&type=MARKET&quantity=" + Num(qty) + "&timestamp=" + std::to_string(NowMs());
    std::string sign = crypto::HmacSha256Hex(c.secret, qs);
    std::string path = o.spot ? "/openApi/spot/v1/trade/order" : "/openApi/swap/v2/trade/order";
    Raw r = Call(L"POST", "https://open-api.bingx.com" + path + "?" + qs + "&signature=" + sign,
                 "X-BX-APIKEY: " + c.key + "\r\n", "");
    json::Value v;
    if (!json::Parse(r.body, v)) return Fail(r.body, r.err);
    if (v["code"].i64(-1) != 0) return Fail(r.body, v["msg"].str());
    const auto& d = v["data"];
    ApiOrderResult res;
    res.ok = true;
    res.id = d["orderId"].str();
    if (res.id.empty() && d["order"].isObject()) res.id = d["order"]["orderId"].str();
    res.status = d["status"].str();
    res.filledQty = qty;
    res.raw = r.body;
    return res;
}

// ---------------------------------------------------------------- Gate
ApiOrderResult GateOrder(const ApiOrder& o) {
    ApiCreds c = ApiLoadCreds(EX_GATE);
    if (!c.Set()) return Fail("", "ключи Gate не заданы");
    Lot l = GetLot(EX_GATE, o.spot, o.base);
    if (!l.ok) return Fail("", "не удалось получить параметры инструмента с Gate");
    std::string sym = Sym(EX_GATE, o.spot, o.base);
    std::string body, path;
    if (o.spot) {
        path = "/api/v4/spot/orders";
        // у Gate рыночная покупка спота задаётся суммой в USDT, продажа — количеством монет
        std::string amount = Num(o.buy ? o.qty * (o.price > 0 ? o.price : 0) : o.qty);
        if (o.buy && !(o.price > 0)) return Fail("", "для покупки на Gate нужна оценка цены");
        if (o.buy) {
            double minQuote = l.minNotional;
            if (minQuote > 0 && o.qty * o.price < minQuote) return Fail("", "сумма меньше минимума биржи");
        }
        body = "{\"currency_pair\":\"" + sym + "\",\"type\":\"market\",\"side\":\"" + (o.buy ? "buy" : "sell") +
               "\",\"amount\":\"" + amount + "\",\"time_in_force\":\"ioc\"}";
    } else {
        path = "/api/v4/futures/usdt/orders";
        if (o.qty < l.minQty) return Fail("", "объём меньше минимума биржи");
        double contracts = InContracts(l, o.qty);
        if (contracts < 1) return Fail("", "объём меньше одного контракта биржи");
        body = "{\"contract\":\"" + sym + "\",\"size\":" + std::to_string((long long)(o.buy ? contracts : -contracts)) +
               ",\"price\":\"0\",\"tif\":\"ioc\"}";
    }
    std::string ts = std::to_string(NowMs() / 1000);
    std::string signStr = "POST\n" + path + "\n\n" + crypto::Sha512Hex(body) + "\n" + ts;
    std::string sign = crypto::HmacSha512Hex(c.secret, signStr);
    std::string headers = "KEY: " + c.key + "\r\nTimestamp: " + ts + "\r\nSIGN: " + sign + "\r\n";
    Raw r = Call(L"POST", "https://api.gateio.ws" + path, headers, body);
    json::Value v;
    if (!json::Parse(r.body, v)) return Fail(r.body, r.err);
    if (!v.has("id")) return Fail(r.body, v["message"].str());
    ApiOrderResult res;
    res.ok = true;
    res.id = v["id"].str();
    res.status = v["status"].str();
    res.filledQty = o.spot ? v["filled_amount"].num() : std::fabs(v["size"].num()) * l.contract;
    res.avgPrice = v["avg_deal_price"].num();
    if (res.avgPrice <= 0) res.avgPrice = v["fill_price"].num();
    res.raw = r.body;
    return res;
}

// ---------------------------------------------------------------- OKX
ApiOrderResult OkxOrder(const ApiOrder& o) {
    ApiCreds c = ApiLoadCreds(EX_OKX);
    if (!c.Set()) return Fail("", "ключи OKX не заданы");
    if (c.pass.empty()) return Fail("", "для OKX нужен пароль API (passphrase)");
    Lot l = GetLot(EX_OKX, o.spot, o.base);
    if (!l.ok) return Fail("", "не удалось получить параметры инструмента с OKX");
    std::string sym = Sym(EX_OKX, o.spot, o.base);
    std::string body;
    if (o.spot) {
        double qty = StepDown(o.qty, l.step);
        if (l.minQty > 0 && qty < l.minQty) return Fail("", "объём меньше минимума биржи");
        body = "{\"instId\":\"" + sym + "\",\"tdMode\":\"cash\",\"side\":\"" + (o.buy ? "buy" : "sell") +
               "\",\"ordType\":\"market\",\"sz\":\"" + Num(qty) + "\"";
        if (o.buy) body += ",\"tgtCcy\":\"base_ccy\"";
        body += "}";
    } else {
        if (o.qty < l.minQty) return Fail("", "объём меньше минимума биржи");
        double contracts = InContracts(l, o.qty);
        if (contracts < 1) return Fail("", "объём меньше одного контракта биржи");
        body = "{\"instId\":\"" + sym + "-SWAP\",\"tdMode\":\"cross\",\"side\":\"" + (o.buy ? "buy" : "sell") +
               "\",\"ordType\":\"market\",\"sz\":\"" + Num(contracts) + "\"}";
    }
    std::string path = "/api/v5/trade/order";
    std::string ts = Iso8601Ms();
    std::string sign = crypto::HmacSha256Base64(c.secret, ts + "POST" + path + body);
    std::string headers = "OK-ACCESS-KEY: " + c.key + "\r\nOK-ACCESS-SIGN: " + sign + "\r\nOK-ACCESS-TIMESTAMP: " + ts +
                          "\r\nOK-ACCESS-PASSPHRASE: " + c.pass + "\r\n";
    Raw r = Call(L"POST", "https://www.okx.com" + path, headers, body);
    json::Value v;
    if (!json::Parse(r.body, v)) return Fail(r.body, r.err);
    if (v["code"].str() != "0") return Fail(r.body, v["msg"].str());
    const auto& d = v["data"].at(0);
    if (d["sCode"].str() != "0") return Fail(r.body, d["sMsg"].str());
    ApiOrderResult res;
    res.ok = true;
    res.id = d["ordId"].str();
    res.status = d["sCode"].str() == "0" ? "ok" : d["sMsg"].str();
    res.filledQty = o.qty;
    res.raw = r.body;
    return res;
}

// ---------------------------------------------------------------- MEXC
ApiOrderResult MexcSpotOrder(const ApiOrder& o) {
    ApiCreds c = ApiLoadCreds(EX_MEXC);
    if (!c.Set()) return Fail("", "ключи MEXC не заданы");
    Lot l = GetLot(EX_MEXC, true, o.base);
    if (!l.ok) return Fail("", "не удалось получить параметры инструмента с MEXC");
    double qty = StepDown(o.qty, l.step);
    if (l.minQty > 0 && qty < l.minQty) return Fail("", "объём меньше минимума биржи");
    std::string sym = Sym(EX_MEXC, true, o.base);
    std::string qs = "symbol=" + sym + "&side=" + (o.buy ? "BUY" : "SELL") + "&type=MARKET&quantity=" + Num(qty) +
                     "&timestamp=" + std::to_string(NowMs()) + "&recvWindow=5000";
    std::string sign = crypto::HmacSha256Hex(c.secret, qs);
    Raw r = Call(L"POST", "https://api.mexc.com/api/v3/order?" + qs + "&signature=" + sign,
                 "X-MEXC-APIKEY: " + c.key + "\r\n", "");
    json::Value v;
    if (!json::Parse(r.body, v)) return Fail(r.body, r.err);
    if (!v.has("orderId") && !v.has("clientOrderId")) return Fail(r.body, v["msg"].str());
    ApiOrderResult res;
    res.ok = true;
    res.id = v["orderId"].str();
    res.status = v["status"].str();
    res.filledQty = v["executedQty"].num();
    res.avgPrice = v["price"].num();
    res.raw = r.body;
    return res;
}

ApiOrderResult MexcFutOrder(const ApiOrder& o) {
    ApiCreds c = ApiLoadCreds(EX_MEXC);
    if (!c.Set()) return Fail("", "ключи MEXC не заданы");
    Lot l = GetLot(EX_MEXC, false, o.base);
    if (!l.ok) return Fail("", "не удалось получить параметры контракта MEXC");
    double contracts = std::floor(o.qty / (l.contract > 0 ? l.contract : 1) + 1e-9);
    if (o.qty < l.minQty || contracts < 1) return Fail("", "объём меньше минимума биржи");
    // side: 1 — открыть лонг, 3 — открыть шорт, 2 — закрыть шорт, 4 — закрыть лонг
    int side = o.close ? (o.buy ? 4 : 2) : (o.buy ? 1 : 3);
    std::string price = Num(o.price > 0 ? o.price : 0);
    std::string body = "{\"symbol\":\"" + Sym(EX_MEXC, false, o.base) + "\",\"price\":\"" + price + "\",\"vol\":" +
                       std::to_string((long long)contracts) + ",\"side\":" + std::to_string(side) +
                       ",\"type\":5,\"openType\":2";
    if (!o.close) body += ",\"leverage\":1";  // 1x: маржа равна стоимости ноги
    body += "}";
    std::string ts = std::to_string(NowMs());
    std::string sign = crypto::HmacSha256Hex(c.secret, c.key + ts + body);
    std::string headers = "ApiKey: " + c.key + "\r\nRequest-Time: " + ts + "\r\nSignature: " + sign + "\r\n";
    Raw r = Call(L"POST", "https://contract.mexc.com/api/v1/private/order/create", headers, body);
    json::Value v;
    if (!json::Parse(r.body, v)) return Fail(r.body, r.err);
    if (!v["success"].boolean) return Fail(r.body, v["message"].str());
    ApiOrderResult res;
    res.ok = true;
    res.id = v["data"]["orderId"].str();
    res.filledQty = o.qty;
    res.raw = r.body;
    return res;
}

// ---------------------------------------------------------------- балансы
void AddBalance(std::vector<ApiBalance>& out, const std::string& asset, double free, double total) {
    if (asset.empty() || (free == 0 && total == 0)) return;
    for (auto& b : out)
        if (b.asset == asset) {
            b.free += free;
            b.total += total;
            return;
        }
    out.push_back({asset, free, total});
}

bool BinanceBalances(std::vector<ApiBalance>& out, std::string& err, bool spot) {
    ApiCreds c = ApiLoadCreds(EX_BINANCE);
    if (!c.Set()) {
        err = "ключи Binance не заданы";
        return false;
    }
    std::string qs = "timestamp=" + std::to_string(NowMs()) + "&recvWindow=5000";
    std::string sign = crypto::HmacSha256Hex(c.secret, qs);
    std::string host = spot ? "https://api.binance.com/api/v3" : "https://fapi.binance.com/fapi/v2";
    std::string path = spot ? "/account" : "/balance";
    Raw r = Call(L"GET", host + path + "?" + qs + "&signature=" + sign, "X-MBX-APIKEY: " + c.key + "\r\n", "");
    json::Value v;
    if (!json::Parse(r.body, v)) {
        err = JsonMsg(r.body, r.err);
        return false;
    }
    if (v.isArray()) {
        for (const auto& b : v.items) {
            double total = b["balance"].num();
            AddBalance(out, b["asset"].str(), b["availableBalance"].num(), total);
        }
    } else if (v["balances"].isArray()) {
        for (const auto& b : v["balances"].items) {
            double free = b["free"].num();
            AddBalance(out, b["asset"].str(), free, free + b["locked"].num());
        }
    } else {
        err = JsonMsg(r.body, "неожиданный ответ Binance");
        return false;
    }
    return true;
}

bool BybitBalances(std::vector<ApiBalance>& out, std::string& err) {
    ApiCreds c = ApiLoadCreds(EX_BYBIT);
    if (!c.Set()) {
        err = "ключи Bybit не заданы";
        return false;
    }
    std::string qs = "accountType=UNIFIED";
    std::string ts = std::to_string(NowMs()), recv = "5000";
    std::string sign = crypto::HmacSha256Hex(c.secret, ts + c.key + recv + qs);
    std::string headers = "X-BAPI-API-KEY: " + c.key + "\r\nX-BAPI-TIMESTAMP: " + ts +
                          "\r\nX-BAPI-RECV-WINDOW: " + recv + "\r\nX-BAPI-SIGN: " + sign + "\r\n";
    Raw r = Call(L"GET", "https://api.bybit.com/v5/account/wallet-balance?" + qs, headers, "");
    json::Value v;
    if (!json::Parse(r.body, v)) {
        err = JsonMsg(r.body, r.err);
        return false;
    }
    if (v["retCode"].i64(-1) != 0) {
        err = v["retMsg"].str();
        return false;
    }
    for (const auto& acc : v["result"]["list"].items)
        for (const auto& b : acc["coin"].items) {
            double free = b["availableToWithdraw"].num(b["walletBalance"].num());
            AddBalance(out, b["coin"].str(), free, b["walletBalance"].num());
        }
    return true;
}

bool BingXBalances(std::vector<ApiBalance>& out, std::string& err) {
    ApiCreds c = ApiLoadCreds(EX_BINGX);
    if (!c.Set()) {
        err = "ключи BingX не заданы";
        return false;
    }
    bool any = false;
    for (int spot = 1; spot >= 0; --spot) {
        std::string qs = "timestamp=" + std::to_string(NowMs());
        std::string sign = crypto::HmacSha256Hex(c.secret, qs);
        std::string path = spot ? "/openApi/spot/v1/account/balance" : "/openApi/swap/v2/user/balance";
        Raw r = Call(L"GET", "https://open-api.bingx.com" + path + "?" + qs + "&signature=" + sign,
                     "X-BX-APIKEY: " + c.key + "\r\n", "");
        json::Value v;
        if (!json::Parse(r.body, v) || v["code"].i64(-1) != 0) continue;
        any = true;
        if (spot) {
            for (const auto& b : v["data"]["balances"].items) {
                double free = b["free"].num();
                AddBalance(out, b["asset"].str(), free, free + b["locked"].num());
            }
        } else {
            const auto& b = v["data"]["balance"];
            AddBalance(out, b["asset"].str(), b["availableMargin"].num(), b["balance"].num());
        }
    }
    if (!any) err = "BingX не принял ключи";
    return any;
}

bool GateBalances(std::vector<ApiBalance>& out, std::string& err) {
    ApiCreds c = ApiLoadCreds(EX_GATE);
    if (!c.Set()) {
        err = "ключи Gate не заданы";
        return false;
    }
    bool any = false;
    struct Item { const char* path; bool spot; };
    for (const Item& it : {Item{"/api/v4/spot/accounts", true}, Item{"/api/v4/futures/usdt/accounts", false}}) {
        std::string ts = std::to_string(NowMs() / 1000);
        std::string signStr = std::string("GET\n") + it.path + "\n\n" + crypto::Sha512Hex("") + "\n" + ts;
        std::string sign = crypto::HmacSha512Hex(c.secret, signStr);
        std::string headers = "KEY: " + c.key + "\r\nTimestamp: " + ts + "\r\nSIGN: " + sign + "\r\n";
        Raw r = Call(L"GET", std::string("https://api.gateio.ws") + it.path, headers, "");
        json::Value v;
        if (!json::Parse(r.body, v)) continue;
        any = true;
        if (it.spot && v.isArray()) {
            for (const auto& b : v.items) AddBalance(out, b["currency"].str(), b["available"].num(),
                                                     b["available"].num() + b["locked"].num());
        } else if (!it.spot && v.isObject()) {
            AddBalance(out, v["currency"].isNull() ? "USDT" : v["currency"].str(), v["available"].num(),
                       v["total"].num());
        }
    }
    if (!any) err = "Gate не принял ключи";
    return any;
}

bool OkxBalances(std::vector<ApiBalance>& out, std::string& err) {
    ApiCreds c = ApiLoadCreds(EX_OKX);
    if (!c.Set() || c.pass.empty()) {
        err = "ключи OKX (или пароль API) не заданы";
        return false;
    }
    std::string path = "/api/v5/account/balance";
    std::string ts = Iso8601Ms();
    std::string sign = crypto::HmacSha256Base64(c.secret, ts + "GET" + path);
    std::string headers = "OK-ACCESS-KEY: " + c.key + "\r\nOK-ACCESS-SIGN: " + sign + "\r\nOK-ACCESS-TIMESTAMP: " + ts +
                          "\r\nOK-ACCESS-PASSPHRASE: " + c.pass + "\r\n";
    Raw r = Call(L"GET", "https://www.okx.com" + path, headers, "");
    json::Value v;
    if (!json::Parse(r.body, v)) {
        err = JsonMsg(r.body, r.err);
        return false;
    }
    if (v["code"].str() != "0") {
        err = v["msg"].str();
        return false;
    }
    for (const auto& d : v["data"].at(0)["details"].items)
        AddBalance(out, d["ccy"].str(), d["availBal"].num(), d["cashBal"].num());
    return true;
}

bool MexcBalances(std::vector<ApiBalance>& out, std::string& err) {
    ApiCreds c = ApiLoadCreds(EX_MEXC);
    if (!c.Set()) {
        err = "ключи MEXC не заданы";
        return false;
    }
    bool any = false;
    // спот — как у Binance
    {
        std::string qs = "timestamp=" + std::to_string(NowMs()) + "&recvWindow=5000";
        std::string sign = crypto::HmacSha256Hex(c.secret, qs);
        Raw r = Call(L"GET", "https://api.mexc.com/api/v3/account?" + qs + "&signature=" + sign,
                     "X-MEXC-APIKEY: " + c.key + "\r\n", "");
        json::Value v;
        if (json::Parse(r.body, v) && v["balances"].isArray()) {
            any = true;
            for (const auto& b : v["balances"].items) {
                double free = b["free"].num();
                AddBalance(out, b["asset"].str(), free, free + b["locked"].num());
            }
        }
    }
    // фьючерсы
    {
        std::string ts = std::to_string(NowMs());
        std::string sign = crypto::HmacSha256Hex(c.secret, c.key + ts);
        std::string headers = "ApiKey: " + c.key + "\r\nRequest-Time: " + ts + "\r\nSignature: " + sign + "\r\n";
        Raw r = Call(L"GET", "https://contract.mexc.com/api/v1/private/account/assets", headers, "");
        json::Value v;
        if (json::Parse(r.body, v) && v["success"].boolean) {
            any = true;
            for (const auto& b : v["data"].items)
                AddBalance(out, b["currency"].str(), b["availableBalance"].num(), b["equity"].num());
        }
    }
    if (!any) err = "MEXC не принял ключи";
    return any;
}

}  // namespace

bool ApiHasKeys(int ex) { return ApiLoadCreds(ex).Set(); }

std::string ApiInstrument(int ex, bool spot, const std::string& base) {
    std::wstring name = std::wstring(ExName(ex)) + (spot ? L" спот " : L" фьюч ");
    return U8(name) + Sym(ex, spot, base);
}

ApiOrderResult ApiMarketOrder(const ApiOrder& o) {
    switch (o.ex) {
        case EX_BINANCE: return BinanceOrder(o);
        case EX_BYBIT: return BybitOrder(o);
        case EX_BINGX: return BingXOrder(o);
        case EX_GATE: return GateOrder(o);
        case EX_OKX: return OkxOrder(o);
        case EX_MEXC: return o.spot ? MexcSpotOrder(o) : MexcFutOrder(o);
        default: return Fail("", "реальная торговля на этой бирже не подключена");
    }
}

bool ApiBalances(int ex, std::vector<ApiBalance>& out, std::string& err) {
    out.clear();
    err.clear();
    switch (ex) {
        case EX_BINANCE: {
            std::string e1, e2;
            bool a = BinanceBalances(out, e1, true);
            bool b = BinanceBalances(out, e2, false);
            if (!a && !b) err = e1.empty() ? e2 : e1;
            return a || b;
        }
        case EX_BYBIT: return BybitBalances(out, err);
        case EX_BINGX: return BingXBalances(out, err);
        case EX_GATE: return GateBalances(out, err);
        case EX_OKX: return OkxBalances(out, err);
        case EX_MEXC: return MexcBalances(out, err);
        default:
            err = "биржа не поддерживается";
            return false;
    }
}
