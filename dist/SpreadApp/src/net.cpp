#include "net.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>

#include "json.h"

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif
#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#endif
#ifndef WINHTTP_DECOMPRESSION_FLAG_ALL
#define WINHTTP_DECOMPRESSION_FLAG_ALL 3
#endif

long long NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

const wchar_t* ExName(int ex) {
    static const wchar_t* names[] = {L"BingX",    L"Gate",        L"Bybit", L"Binance",
                                     L"OKX",      L"AsterDex",    L"Hyperliquid", L"MEXC"};
    return (ex >= 0 && ex < EX_COUNT) ? names[ex] : L"?";
}

// ---------------------------------------------------------------- HTTP
static HINTERNET Session() {
    static HINTERNET s = [] {
        HINTERNET h = WinHttpOpen(L"SpreadApp/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
        if (!h)
            h = WinHttpOpen(L"SpreadApp/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
        if (h) WinHttpSetTimeouts(h, 10000, 10000, 15000, 25000);
        return h;
    }();
    return s;
}

static std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static std::string NetError(DWORD code) {
    switch (code) {
        case 12002: return "таймаут (биржа не ответила)";
        case 12007: return "не найден адрес (нет интернета или DNS)";
        case 12029: return "не удалось подключиться (сайт заблокирован?)";
        case 12030: return "соединение оборвалось";
        case 12175: return "ошибка SSL";
        default: return "ошибка сети, код " + std::to_string(code);
    }
}

// GET или POST (тело — JSON). Hyperliquid принимает только POST.
// extra — дополнительные заголовки: ими подписываются запросы к приватному API бирж.
static std::string HttpRequest(const wchar_t* verb, const std::string& url, const std::string* body,
                               const std::string& extraHeaders, std::string& err, int* statusOut = nullptr) {
    err.clear();
    HINTERNET ses = Session();
    if (!ses) {
        err = "WinHTTP не запустился";
        return {};
    }
    std::wstring wurl = Widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[4096] = {}, extra[4096] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 4095;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 4095;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        err = "неверный адрес";
        return {};
    }
    std::wstring fullPath = std::wstring(path, uc.dwUrlPathLength) + std::wstring(extra, uc.dwExtraInfoLength);

    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (!con) {
        err = NetError(GetLastError());
        return {};
    }
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET req = WinHttpOpenRequest(con, verb, fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!req) {
        err = NetError(GetLastError());
        WinHttpCloseHandle(con);
        return {};
    }
    DWORD dec = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &dec, sizeof(dec));

    std::string resp;
    DWORD lastErr = 0;
    std::string head = "Accept: application/json\r\n";
    if (body) head += "Content-Type: application/json\r\n";
    head += extraHeaders;
    std::wstring whead = Widen(head);
    std::string postBody = body ? *body : std::string();
    LPVOID data = body ? (LPVOID)postBody.data() : WINHTTP_NO_REQUEST_DATA;
    DWORD len = body ? (DWORD)postBody.size() : 0;
    bool ok = WinHttpSendRequest(req, whead.c_str(), (DWORD)-1L, data, len, len, 0) &&
              WinHttpReceiveResponse(req, nullptr);
    if (!ok) lastErr = GetLastError();
    DWORD status = 0;
    if (ok) {
        DWORD sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &sz, WINHTTP_NO_HEADER_INDEX);
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(req, &avail)) {
                ok = false;
                lastErr = GetLastError();
                break;
            }
            if (avail == 0) break;
            size_t old = resp.size();
            resp.resize(old + avail);
            DWORD got = 0;
            if (!WinHttpReadData(req, &resp[old], avail, &got)) {
                ok = false;
                lastErr = GetLastError();
                break;
            }
            resp.resize(old + got);
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(con);

    if (statusOut) *statusOut = ok ? (int)status : 0;
    if (!ok) {
        err = NetError(lastErr);
        return {};
    }
    if (status == 429 || status == 418) {
        err = "биржа просит реже (лимит запросов, HTTP " + std::to_string(status) + ")";
        return {};
    }
    if (status == 451 || status == 403) {
        err = "биржа ограничила доступ из вашего региона (HTTP " + std::to_string(status) + ") — может понадобиться VPN";
        return {};
    }
    if (status != 200) {
        err = "HTTP " + std::to_string(status);
        return resp;  // тело может содержать объяснение от биржи — пусть решает вызывающий
    }
    return resp;
}

std::string HttpGet(const std::string& url, std::string& err) { return HttpRequest(L"GET", url, nullptr, {}, err); }
std::string HttpPost(const std::string& url, const std::string& body, std::string& err) {
    return HttpRequest(L"POST", url, &body, {}, err);
}
std::string HttpSigned(const wchar_t* method, const std::string& url, const std::string& headers,
                       const std::string& body, std::string& err, int* status) {
    return HttpRequest(method, url, body.empty() ? nullptr : &body, headers, err, status);
}

// ---------------------------------------------------------------- помощники
static bool ParseBody(const std::string& body, json::Value& v, std::string& err) {
    if (!err.empty()) return false;
    if (!json::Parse(body, v)) {
        err = "биржа прислала непонятный ответ";
        return false;
    }
    return true;
}
static bool GetJson(const std::string& url, json::Value& v, std::string& err) {
    std::string body = HttpGet(url, err);
    return ParseBody(body, v, err);
}
static bool PostJson(const std::string& url, const std::string& req, json::Value& v, std::string& err) {
    std::string body = HttpPost(url, req, err);
    return ParseBody(body, v, err);
}

static std::string ApiError(const json::Value& v) {
    std::string msg = v["msg"].str();
    if (msg.empty()) msg = v["retMsg"].str();
    if (msg.empty()) msg = v["message"].str();
    if (msg.empty()) msg = "неожиданный формат ответа";
    return "ошибка API: " + msg;
}

static bool CutSuffix(const std::string& s, const char* suffix, std::string& base) {
    size_t n = strlen(suffix);
    if (s.size() <= n || s.compare(s.size() - n, n, suffix) != 0) return false;
    base = s.substr(0, s.size() - n);
    return true;
}

static std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            o += (char)c;
        else {
            o += '%';
            o += hex[c >> 4];
            o += hex[c & 15];
        }
    }
    return o;
}

// ---------------------------------------------------------------- Binance и AsterDex (одинаковый API)
// Тикеры за 24 часа (объём, последняя цена, у спота — и лучшие цены). Пары, где торги остановлены больше
// двух суток назад, пропускаем. Для фьючерсов лучшие цены берутся отдельным запросом bookTicker.
static bool BinanceTickers(const std::string& url, Market& out, std::string& err) {
    json::Value v;
    if (!GetJson(url, v, err)) return false;
    if (!v.isArray()) { err = ApiError(v); return false; }
    long long now = NowMs();
    for (const auto& t : v.items) {
        std::string base;
        if (!CutSuffix(t["symbol"].str(), "USDT", base)) continue;
        if (now - t["closeTime"].i64() > 2LL * 86400000) continue;
        Quote q;
        q.bid = t["bidPrice"].num();
        q.ask = t["askPrice"].num();
        q.last = t["lastPrice"].num();
        q.vol = t["quoteVolume"].num();
        out[base] = q;
    }
    return true;
}

static bool BinanceBook(const std::string& url, Market& out, std::string& err) {
    json::Value v;
    if (!GetJson(url, v, err)) return false;
    if (!v.isArray()) { err = ApiError(v); return false; }
    for (const auto& t : v.items) {
        std::string base;
        if (!CutSuffix(t["symbol"].str(), "USDT", base)) continue;
        auto it = out.find(base);
        if (it == out.end()) continue;
        it->second.bid = t["bidPrice"].num();
        it->second.ask = t["askPrice"].num();
    }
    return true;
}

// Биржи с API как у Binance (Binance и AsterDex): одни и те же запросы, разные адреса.
struct BnHost {
    const char* spot;  // спот: .../ticker/24hr, .../klines, .../depth
    const char* fut;   // бессрочные фьючерсы USDT
};
static const BnHost* BnLike(int ex) {
    static const BnHost binance = {"https://api.binance.com/api/v3", "https://fapi.binance.com/fapi/v1"};
    static const BnHost aster = {"https://sapi.asterdex.com/api/v1", "https://fapi.asterdex.com/fapi/v1"};
    return ex == EX_BINANCE ? &binance : ex == EX_ASTER ? &aster : nullptr;
}

// Интервал фандинга из fundingInfo (у Binance там только монеты с нестандартным интервалом, остальные — 8 ч).
// Кешируем на 10 минут отдельно для каждой биржи.
struct BnIntervals {
    std::unordered_map<std::string, double> hours;
    long long time = 0;
};
static std::mutex g_bnMx;
static BnIntervals g_bnIntervals[EX_COUNT];

static void RefreshBnIntervals(int ex, const BnHost& host) {
    {
        std::lock_guard<std::mutex> lk(g_bnMx);
        if (g_bnIntervals[ex].time > 0 && NowMs() - g_bnIntervals[ex].time < 10 * 60 * 1000) return;
    }
    json::Value v;
    std::string err;
    if (!GetJson(std::string(host.fut) + "/fundingInfo", v, err) || !v.isArray()) return;
    std::unordered_map<std::string, double> m;
    for (const auto& c : v.items) {
        std::string base;
        if (!CutSuffix(c["symbol"].str(), "USDT", base)) continue;
        double h = c["fundingIntervalHours"].num(8);
        if (h > 0) m[base] = h;
    }
    std::lock_guard<std::mutex> lk(g_bnMx);
    g_bnIntervals[ex].hours.swap(m);
    g_bnIntervals[ex].time = NowMs();
}

// ---------------------------------------------------------------- OKX
// Ответ: {"code":"0","data":[...]}. Спот — BTC-USDT, бессрочные фьючерсы — BTC-USDT-SWAP.
static bool OkxData(const std::string& url, json::Value& v, std::string& err) {
    if (!GetJson(url, v, err)) return false;
    if (!v["data"].isArray()) {
        err = ApiError(v);
        return false;
    }
    return true;
}

static bool OkxTickers(bool spot, Market& out, std::string& err) {
    json::Value v;
    if (!OkxData(std::string("https://www.okx.com/api/v5/market/tickers?instType=") + (spot ? "SPOT" : "SWAP"), v, err))
        return false;
    for (const auto& t : v["data"].items) {
        std::string base;
        if (!CutSuffix(t["instId"].str(), spot ? "-USDT" : "-USDT-SWAP", base)) continue;
        Quote q;
        q.bid = t["bidPx"].num();
        q.ask = t["askPx"].num();
        q.last = t["last"].num();
        // у спота volCcy24h — объём в USDT, у фьючерса — в монетах
        q.vol = spot ? t["volCcy24h"].num() : t["volCcy24h"].num() * q.last;
        out[base] = q;
    }
    return true;
}

// ---------------------------------------------------------------- Hyperliquid
// Все запросы — POST на /info с JSON. Подключены только бессрочные фьючерсы (расчёты в USDC ≈ USDT).
static const char* kHlInfo = "https://api.hyperliquid.xyz/info";

// У Hyperliquid «мелкие» монеты идут пачкой по 1000: kPEPE = 1000PEPE (как у Binance/Bybit) — так они совпадут
static std::string HlToBase(const std::string& coin) {
    if (coin.size() > 1 && coin[0] == 'k' && coin[1] >= 'A' && coin[1] <= 'Z') return "1000" + coin.substr(1);
    return coin;
}
static std::string HlCoin(const std::string& base) {
    if (base.size() > 4 && base.compare(0, 4, "1000") == 0 && base[4] >= 'A' && base[4] <= 'Z') return "k" + base.substr(4);
    return base;
}

// Цены и фандинг всех фьючерсов одним запросом. Лучшие bid/ask — impactPxs (цены исполнения на небольшой объём),
// если их нет — средняя цена.
static bool HlPerps(Market* market, std::vector<FundingRow>* funding, std::string& err) {
    json::Value v;
    if (!PostJson(kHlInfo, "{\"type\":\"metaAndAssetCtxs\"}", v, err)) return false;
    const auto& uni = v.at(0)["universe"];
    const auto& ctx = v.at(1);
    if (!uni.isArray() || !ctx.isArray()) { err = ApiError(v); return false; }
    long long nextHour = (NowMs() / 3600000 + 1) * 3600000;  // фандинг платится каждый час
    for (size_t i = 0; i < uni.items.size() && i < ctx.items.size(); ++i) {
        const auto& u = uni.items[i];
        const auto& c = ctx.items[i];
        if (u["isDelisted"].boolean) continue;
        std::string base = HlToBase(u["name"].str());
        if (base.empty()) continue;
        double mid = c["midPx"].num(c["markPx"].num());
        const auto& imp = c["impactPxs"];
        Quote q;
        q.bid = imp.isArray() ? imp.at(0).num(mid) : mid;
        q.ask = imp.isArray() ? imp.at(1).num(mid) : mid;
        q.last = c["markPx"].num(mid);
        q.vol = c["dayNtlVlm"].num();
        if (market) (*market)[base] = q;
        if (funding) {
            FundingRow r;
            r.base = base;
            r.rate = c["funding"].num();
            r.intervalH = 1;
            r.nextMs = nextHour;
            r.vol = q.vol;
            funding->push_back(r);
        }
    }
    return true;
}

// ---------------------------------------------------------------- MEXC
// Спот — API как у Binance (api.mexc.com/api/v3), фьючерсы — свой контрактный API (contract.mexc.com):
// ответ {"success":true,"code":0,"data":...}, монеты вида BTC_USDT.
static const char* kMexcSpot = "https://api.mexc.com/api/v3";
static const char* kMexcFut = "https://contract.mexc.com/api/v1/contract";

static bool MexcData(const std::string& url, json::Value& v, std::string& err) {
    if (!GetJson(url, v, err)) return false;
    if (!v["success"].boolean) {
        err = ApiError(v);
        return false;
    }
    return true;
}

static bool MexcFutures(Market& out, std::string& err) {
    json::Value v;
    if (!MexcData(std::string(kMexcFut) + "/ticker", v, err)) return false;
    const auto& d = v["data"];
    if (!d.isArray()) { err = ApiError(v); return false; }
    for (const auto& t : d.items) {
        std::string base;
        if (!CutSuffix(t["symbol"].str(), "_USDT", base)) continue;
        Quote q;
        q.bid = t["bid1"].num();
        q.ask = t["ask1"].num();
        q.last = t["lastPrice"].num();
        q.vol = t["amount24"].num();  // оборот в USDT (volume24 — в контрактах)
        out[base] = q;
    }
    return true;
}

// ---------------------------------------------------------------- спот
bool FetchSpot(int ex, Market& out, std::string& err) {
    out.clear();
    json::Value v;
    if (!ExHasSpot(ex)) {  // спот этой биржи не подключён — пустой рынок, это не ошибка
        err.clear();
        return true;
    }
    if (ex == EX_MEXC) {
        if (!BinanceTickers(std::string(kMexcSpot) + "/ticker/24hr", out, err)) return false;
    } else if (ex == EX_BINGX) {
        if (!GetJson("https://open-api.bingx.com/openApi/spot/v1/ticker/24hr?timestamp=" + std::to_string(NowMs()), v,
                     err))
            return false;
        const auto& d = v["data"];
        if (!d.isArray()) { err = ApiError(v); return false; }
        for (const auto& t : d.items) {
            std::string base;
            if (!CutSuffix(t["symbol"].str(), "-USDT", base)) continue;
            Quote q;
            q.bid = t["bidPrice"].num();
            q.ask = t["askPrice"].num();
            q.last = t["lastPrice"].num();
            q.vol = t["quoteVolume"].num();
            out[base] = q;
        }
    } else if (ex == EX_GATE) {
        if (!GetJson("https://api.gateio.ws/api/v4/spot/tickers", v, err)) return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        for (const auto& t : v.items) {
            std::string base;
            if (!CutSuffix(t["currency_pair"].str(), "_USDT", base)) continue;
            Quote q;
            q.bid = t["highest_bid"].num();
            q.ask = t["lowest_ask"].num();
            q.last = t["last"].num();
            q.vol = t["quote_volume"].num();
            out[base] = q;
        }
    } else if (const BnHost* bn = BnLike(ex)) {
        if (!BinanceTickers(std::string(bn->spot) + "/ticker/24hr", out, err)) return false;
        // у AsterDex в 24ч-тикере спота лучшие цены бывают устаревшими — уточняем по стакану
        if (ex == EX_ASTER && !BinanceBook(std::string(bn->spot) + "/ticker/bookTicker", out, err)) return false;
    } else if (ex == EX_OKX) {
        if (!OkxTickers(true, out, err)) return false;
    } else {
        if (!GetJson("https://api.bybit.com/v5/market/tickers?category=spot", v, err)) return false;
        const auto& list = v["result"]["list"];
        if (!list.isArray()) { err = ApiError(v); return false; }
        for (const auto& t : list.items) {
            std::string base;
            if (!CutSuffix(t["symbol"].str(), "USDT", base)) continue;
            Quote q;
            q.bid = t["bid1Price"].num();
            q.ask = t["ask1Price"].num();
            q.last = t["lastPrice"].num();
            q.vol = t["turnover24h"].num();
            out[base] = q;
        }
    }
    if (out.empty()) {
        err = "биржа вернула пустой список";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- фьючерсы (бессрочные USDT)
bool FetchFutures(int ex, Market& out, std::string& err) {
    out.clear();
    json::Value v;
    if (ex == EX_HYPER) {
        if (!HlPerps(&out, nullptr, err)) return false;
    } else if (ex == EX_MEXC) {
        if (!MexcFutures(out, err)) return false;
    } else if (ex == EX_BINGX) {
        if (!GetJson("https://open-api.bingx.com/openApi/swap/v2/quote/ticker", v, err)) return false;
        const auto& d = v["data"];
        if (!d.isArray()) { err = ApiError(v); return false; }
        for (const auto& t : d.items) {
            std::string base;
            if (!CutSuffix(t["symbol"].str(), "-USDT", base)) continue;
            Quote q;
            q.bid = t["bidPrice"].num();
            q.ask = t["askPrice"].num();
            q.last = t["lastPrice"].num();
            q.vol = t["quoteVolume"].num();
            out[base] = q;
        }
    } else if (ex == EX_GATE) {
        if (!GetJson("https://api.gateio.ws/api/v4/futures/usdt/tickers", v, err)) return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        for (const auto& t : v.items) {
            std::string base;
            if (!CutSuffix(t["contract"].str(), "_USDT", base)) continue;
            Quote q;
            q.bid = t["highest_bid"].num();
            q.ask = t["lowest_ask"].num();
            q.last = t["last"].num();
            q.vol = t["volume_24h_quote"].num();
            out[base] = q;
        }
    } else if (const BnHost* bn = BnLike(ex)) {
        if (!BinanceTickers(std::string(bn->fut) + "/ticker/24hr", out, err)) return false;
        if (!BinanceBook(std::string(bn->fut) + "/ticker/bookTicker", out, err)) return false;
    } else if (ex == EX_OKX) {
        if (!OkxTickers(false, out, err)) return false;
    } else {
        if (!GetJson("https://api.bybit.com/v5/market/tickers?category=linear", v, err)) return false;
        const auto& list = v["result"]["list"];
        if (!list.isArray()) { err = ApiError(v); return false; }
        for (const auto& t : list.items) {
            std::string base;
            if (!CutSuffix(t["symbol"].str(), "USDT", base)) continue;
            Quote q;
            q.bid = t["bid1Price"].num();
            q.ask = t["ask1Price"].num();
            q.last = t["lastPrice"].num();
            q.vol = t["turnover24h"].num();
            out[base] = q;
        }
    }
    if (out.empty()) {
        err = "биржа вернула пустой список";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- фандинг
// У Gate интервал и время выплаты лежат в списке контрактов (большой файл) — кешируем на 10 минут.
struct GateContractInfo {
    double intervalH = 8;
    long long nextMs = 0;
};
static std::mutex g_gateMx;
static std::unordered_map<std::string, GateContractInfo> g_gateContracts;
static long long g_gateContractsTime = 0;

static void RefreshGateContracts() {
    {
        std::lock_guard<std::mutex> lk(g_gateMx);
        if (NowMs() - g_gateContractsTime < 10 * 60 * 1000 && !g_gateContracts.empty()) return;
    }
    json::Value v;
    std::string err;
    if (!GetJson("https://api.gateio.ws/api/v4/futures/usdt/contracts", v, err) || !v.isArray()) return;
    std::unordered_map<std::string, GateContractInfo> m;
    for (const auto& c : v.items) {
        std::string base;
        if (!CutSuffix(c["name"].str(), "_USDT", base)) continue;
        GateContractInfo gi;
        double sec = c["funding_interval"].num(28800);
        gi.intervalH = sec > 0 ? sec / 3600.0 : 8;
        gi.nextMs = c["funding_next_apply"].i64() * 1000;
        m[base] = gi;
    }
    std::lock_guard<std::mutex> lk(g_gateMx);
    g_gateContracts.swap(m);
    g_gateContractsTime = NowMs();
}

bool FetchFunding(int ex, std::vector<FundingRow>& out, std::string& err) {
    out.clear();
    json::Value v;
    if (ex == EX_HYPER) {
        if (!HlPerps(nullptr, &out, err)) return false;
    } else if (ex == EX_MEXC) {
        if (!MexcData(std::string(kMexcFut) + "/funding_rate", v, err)) return false;
        const auto& d = v["data"];
        if (!d.isArray()) { err = ApiError(v); return false; }
        Market fut;
        std::string err2;
        MexcFutures(fut, err2);  // объёмы
        for (const auto& t : d.items) {
            FundingRow r;
            if (!CutSuffix(t["symbol"].str(), "_USDT", r.base)) continue;
            r.rate = t["fundingRate"].num();
            r.intervalH = t["collectCycle"].num(8);
            r.nextMs = t["nextSettleTime"].i64();
            auto it = fut.find(r.base);
            if (it != fut.end()) r.vol = it->second.vol;
            out.push_back(r);
        }
    } else if (ex == EX_BINGX) {
        if (!GetJson("https://open-api.bingx.com/openApi/swap/v2/quote/premiumIndex", v, err)) return false;
        const auto& d = v["data"];
        if (!d.isArray()) { err = ApiError(v); return false; }
        Market fut;
        std::string err2;
        FetchFutures(EX_BINGX, fut, err2);  // для объёмов
        for (const auto& t : d.items) {
            FundingRow r;
            if (!CutSuffix(t["symbol"].str(), "-USDT", r.base)) continue;
            r.rate = t["lastFundingRate"].num();
            r.nextMs = t["nextFundingTime"].i64();
            r.intervalH = t["fundingIntervalHours"].num(8);
            auto it = fut.find(r.base);
            if (it != fut.end()) r.vol = it->second.vol;
            out.push_back(r);
        }
    } else if (ex == EX_GATE) {
        if (!GetJson("https://api.gateio.ws/api/v4/futures/usdt/tickers", v, err)) return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        RefreshGateContracts();
        std::lock_guard<std::mutex> lk(g_gateMx);
        long long now = NowMs();
        for (const auto& t : v.items) {
            FundingRow r;
            if (!CutSuffix(t["contract"].str(), "_USDT", r.base)) continue;
            r.rate = t["funding_rate"].num();
            r.vol = t["volume_24h_quote"].num();
            auto it = g_gateContracts.find(r.base);
            if (it != g_gateContracts.end()) {
                r.intervalH = it->second.intervalH;
                long long next = it->second.nextMs;
                long long step = (long long)(r.intervalH * 3600000.0);
                if (next > 0 && step > 0)
                    while (next < now) next += step;  // кеш мог устареть
                r.nextMs = next;
            }
            out.push_back(r);
        }
    } else if (const BnHost* bn = BnLike(ex)) {
        if (!GetJson(std::string(bn->fut) + "/premiumIndex", v, err)) return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        Market fut;
        std::string err2;
        FetchFutures(ex, fut, err2);  // объёмы и список торгуемых контрактов
        RefreshBnIntervals(ex, *bn);
        std::lock_guard<std::mutex> lk(g_bnMx);
        const auto& hours = g_bnIntervals[ex].hours;
        for (const auto& t : v.items) {
            FundingRow r;
            if (!CutSuffix(t["symbol"].str(), "USDT", r.base)) continue;
            auto it = fut.find(r.base);
            if (!fut.empty() && it == fut.end()) continue;  // контракт не торгуется
            r.rate = t["lastFundingRate"].num();
            r.nextMs = t["nextFundingTime"].i64();
            auto iv = hours.find(r.base);
            r.intervalH = iv != hours.end() ? iv->second : 8;
            if (it != fut.end()) r.vol = it->second.vol;
            out.push_back(r);
        }
    } else if (ex == EX_OKX) {
        if (!OkxData("https://www.okx.com/api/v5/public/funding-rate?instId=ANY", v, err)) return false;
        Market fut;
        std::string err2;
        OkxTickers(false, fut, err2);  // объёмы
        for (const auto& t : v["data"].items) {
            FundingRow r;
            if (!CutSuffix(t["instId"].str(), "-USDT-SWAP", r.base)) continue;
            r.rate = t["fundingRate"].num();
            long long prev = t["prevFundingTime"].i64(), cur = t["fundingTime"].i64(), next = t["nextFundingTime"].i64();
            r.nextMs = cur;  // fundingTime — ближайшая выплата
            long long step = prev > 0 && cur > prev ? cur - prev : next > cur && cur > 0 ? next - cur : 0;
            r.intervalH = step > 0 ? step / 3600000.0 : 8;
            auto it = fut.find(r.base);
            if (it != fut.end()) r.vol = it->second.vol;
            out.push_back(r);
        }
    } else {
        if (!GetJson("https://api.bybit.com/v5/market/tickers?category=linear", v, err)) return false;
        const auto& list = v["result"]["list"];
        if (!list.isArray()) { err = ApiError(v); return false; }
        for (const auto& t : list.items) {
            FundingRow r;
            if (!CutSuffix(t["symbol"].str(), "USDT", r.base)) continue;
            r.rate = t["fundingRate"].num();
            r.nextMs = t["nextFundingTime"].i64();
            r.intervalH = t["fundingIntervalHour"].num(8);
            r.vol = t["turnover24h"].num();
            out.push_back(r);
        }
    }
    if (out.empty()) {
        err = "биржа вернула пустой список";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- свечи
bool FetchCandles(int ex, bool spot, const std::string& base, int tfMin, int limit, std::vector<Candle>& out,
                  std::string& err) {
    out.clear();
    json::Value v;
    std::string b = UrlEncode(base);
    std::string tf = tfMin >= 60 ? "1h" : std::to_string(tfMin) + "m";
    std::string lim = std::to_string(limit);
    if (ex == EX_MEXC) {
        if (spot) {  // как у Binance, но час — «60m»
            std::string itv = tfMin >= 60 ? "60m" : tf;
            if (!GetJson(std::string(kMexcSpot) + "/klines?symbol=" + b + "USDT&interval=" + itv + "&limit=" + lim, v, err))
                return false;
            if (!v.isArray()) { err = ApiError(v); return false; }
            for (const auto& k : v.items) {  // [время мс, o, h, l, c, объём, время закрытия, объём в USDT]
                Candle c;
                c.t = k.at(0).num() / 1000.0;
                c.o = k.at(1).num();
                c.h = k.at(2).num();
                c.l = k.at(3).num();
                c.c = k.at(4).num();
                c.v = k.at(7).num();
                out.push_back(c);
            }
        } else {  // фьючерсы: интервал Min1/Min5/Min15/Min60, время в секундах, данные — колонками
            long long end = NowMs() / 1000, start = end - (long long)limit * tfMin * 60;
            std::string url = std::string(kMexcFut) + "/kline/" + b + "_USDT?interval=Min" + std::to_string(tfMin) +
                              "&start=" + std::to_string(start) + "&end=" + std::to_string(end);
            if (!MexcData(url, v, err)) return false;
            const auto& d = v["data"];
            const auto& tm = d["time"];
            if (!tm.isArray()) { err = ApiError(v); return false; }
            for (size_t i = 0; i < tm.items.size(); ++i) {
                Candle c;
                c.t = tm.at(i).num();
                c.o = d["open"].at(i).num();
                c.h = d["high"].at(i).num();
                c.l = d["low"].at(i).num();
                c.c = d["close"].at(i).num();
                c.v = d["amount"].at(i).num();  // оборот в USDT
                out.push_back(c);
            }
        }
    } else if (ex == EX_HYPER) {
        if (spot) {
            err = "у Hyperliquid в программе только фьючерсы";
            return false;
        }
        long long end = NowMs(), start = end - (long long)limit * tfMin * 60000;
        std::string req = "{\"type\":\"candleSnapshot\",\"req\":{\"coin\":\"" + HlCoin(base) + "\",\"interval\":\"" + tf +
                          "\",\"startTime\":" + std::to_string(start) + ",\"endTime\":" + std::to_string(end) + "}}";
        if (!PostJson(kHlInfo, req, v, err)) return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        for (const auto& k : v.items) {  // {t, T, s, i, o, c, h, l, v — объём в монетах, n}
            Candle c;
            c.t = k["t"].num() / 1000.0;
            c.o = k["o"].num();
            c.h = k["h"].num();
            c.l = k["l"].num();
            c.c = k["c"].num();
            c.v = k["v"].num() * c.c;
            out.push_back(c);
        }
    } else if (ex == EX_BINGX) {
        if (spot) {
            if (!GetJson("https://open-api.bingx.com/openApi/spot/v2/market/kline?symbol=" + b + "-USDT&interval=" + tf +
                             "&limit=" + lim + "&timestamp=" + std::to_string(NowMs()),
                         v, err))
                return false;
            const auto& d = v["data"];
            if (!d.isArray()) { err = ApiError(v); return false; }
            for (const auto& k : d.items) {  // [время, o, h, l, c, объём, время закрытия, объём в USDT]
                Candle c;
                c.t = k.at(0).num() / 1000.0;
                c.o = k.at(1).num();
                c.h = k.at(2).num();
                c.l = k.at(3).num();
                c.c = k.at(4).num();
                c.v = k.at(7).num();
                out.push_back(c);
            }
        } else {
            if (!GetJson("https://open-api.bingx.com/openApi/swap/v3/quote/klines?symbol=" + b + "-USDT&interval=" + tf +
                             "&limit=" + lim,
                         v, err))
                return false;
            const auto& d = v["data"];
            if (!d.isArray()) { err = ApiError(v); return false; }
            for (const auto& k : d.items) {
                Candle c;
                c.t = k["time"].num() / 1000.0;
                c.o = k["open"].num();
                c.h = k["high"].num();
                c.l = k["low"].num();
                c.c = k["close"].num();
                c.v = k["volume"].num() * c.c;
                out.push_back(c);
            }
        }
    } else if (ex == EX_GATE) {
        if (spot) {
            if (!GetJson("https://api.gateio.ws/api/v4/spot/candlesticks?currency_pair=" + b + "_USDT&interval=" + tf +
                             "&limit=" + lim,
                         v, err))
                return false;
            if (!v.isArray()) { err = ApiError(v); return false; }
            for (const auto& k : v.items) {  // [время, объём USDT, close, high, low, open, объём, закрыта]
                Candle c;
                c.t = k.at(0).num();
                c.v = k.at(1).num();
                c.c = k.at(2).num();
                c.h = k.at(3).num();
                c.l = k.at(4).num();
                c.o = k.at(5).num();
                out.push_back(c);
            }
        } else {
            if (!GetJson("https://api.gateio.ws/api/v4/futures/usdt/candlesticks?contract=" + b + "_USDT&interval=" + tf +
                             "&limit=" + lim,
                         v, err))
                return false;
            if (!v.isArray()) { err = ApiError(v); return false; }
            for (const auto& k : v.items) {
                Candle c;
                c.t = k["t"].num();
                c.o = k["o"].num();
                c.h = k["h"].num();
                c.l = k["l"].num();
                c.c = k["c"].num();
                c.v = k["sum"].num();
                out.push_back(c);
            }
        }
    } else if (const BnHost* bn = BnLike(ex)) {
        std::string url = std::string(spot ? bn->spot : bn->fut) + "/klines?symbol=";
        if (!GetJson(url + b + "USDT&interval=" + tf + "&limit=" + lim, v, err)) return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        for (const auto& k : v.items) {  // [время мс, o, h, l, c, объём, время закрытия, объём в USDT, ...]
            Candle c;
            c.t = k.at(0).num() / 1000.0;
            c.o = k.at(1).num();
            c.h = k.at(2).num();
            c.l = k.at(3).num();
            c.c = k.at(4).num();
            c.v = k.at(7).num();
            out.push_back(c);
        }
    } else if (ex == EX_OKX) {
        // OKX отдаёт не больше 300 свечей за запрос (новые первыми) — догружаем старые страницами через after
        std::string inst = b + (spot ? "-USDT" : "-USDT-SWAP");
        std::string bar = tfMin >= 60 ? "1H" : std::to_string(tfMin) + "m";
        std::string after;
        while ((int)out.size() < limit) {
            int want = std::min(300, limit - (int)out.size());
            std::string url = "https://www.okx.com/api/v5/market/candles?instId=" + inst + "&bar=" + bar +
                              "&limit=" + std::to_string(want) + (after.empty() ? "" : "&after=" + after);
            if (!OkxData(url, v, err)) {
                if (out.empty()) return false;
                err.clear();  // первая страница есть — показываем, что успели
                break;
            }
            const auto& d = v["data"];
            if (d.items.empty()) break;
            for (const auto& k : d.items) {  // [время мс, o, h, l, c, объём, объём в монетах, объём в USDT, закрыта]
                Candle c;
                c.t = k.at(0).num() / 1000.0;
                c.o = k.at(1).num();
                c.h = k.at(2).num();
                c.l = k.at(3).num();
                c.c = k.at(4).num();
                c.v = k.at(7).num();
                out.push_back(c);
            }
            after = d.items.back().at(0).str();
            if ((int)d.items.size() < want) break;
        }
    } else {
        std::string itv = std::to_string(tfMin);
        if (!GetJson(std::string("https://api.bybit.com/v5/market/kline?category=") + (spot ? "spot" : "linear") +
                         "&symbol=" + b + "USDT&interval=" + itv + "&limit=" + lim,
                     v, err))
            return false;
        const auto& list = v["result"]["list"];
        if (!list.isArray()) { err = ApiError(v); return false; }
        for (const auto& k : list.items) {  // [время мс, o, h, l, c, объём, оборот USDT]
            Candle c;
            c.t = k.at(0).num() / 1000.0;
            c.o = k.at(1).num();
            c.h = k.at(2).num();
            c.l = k.at(3).num();
            c.c = k.at(4).num();
            c.v = k.at(6).num();
            out.push_back(c);
        }
    }
    out.erase(std::remove_if(out.begin(), out.end(), [](const Candle& c) { return !(c.c > 0) || c.t <= 0; }),
              out.end());
    std::sort(out.begin(), out.end(), [](const Candle& a, const Candle& c2) { return a.t < c2.t; });
    if (out.empty()) {
        err = "свечей нет";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- история ставок фандинга
bool FetchFundingHistory(int ex, const std::string& base, std::vector<FundingPoint>& out, std::string& err) {
    out.clear();
    json::Value v;
    std::string b = UrlEncode(base);
    if (ex == EX_MEXC) {
        // по 100 выплат на страницу, новые первыми — берём три страницы
        for (int page = 1; page <= 3; ++page) {
            std::string url = std::string(kMexcFut) + "/funding_rate/history?symbol=" + b +
                              "_USDT&page_num=" + std::to_string(page) + "&page_size=100";
            if (!MexcData(url, v, err)) {
                if (out.empty()) return false;
                err.clear();
                break;
            }
            const auto& list = v["data"]["resultList"];
            if (!list.isArray() || list.items.empty()) break;
            for (const auto& k : list.items) out.push_back({k["settleTime"].num() / 1000.0, k["fundingRate"].num()});
            if (list.items.size() < 100) break;
        }
    } else if (ex == EX_HYPER) {
        // фандинг каждый час, по 500 выплат за запрос от startTime — за 30 дней нужно две страницы
        long long start = NowMs() - 30LL * 86400000;
        for (int page = 0; page < 3; ++page) {
            std::string req = "{\"type\":\"fundingHistory\",\"coin\":\"" + HlCoin(base) +
                              "\",\"startTime\":" + std::to_string(start) + "}";
            if (!PostJson(kHlInfo, req, v, err)) {
                if (out.empty()) return false;
                err.clear();
                break;
            }
            if (!v.isArray() || v.items.empty()) break;
            for (const auto& k : v.items) out.push_back({k["time"].num() / 1000.0, k["fundingRate"].num()});
            start = v.items.back()["time"].i64() + 1;
            if (v.items.size() < 500) break;
        }
    } else if (ex == EX_BINGX) {
        if (!GetJson("https://open-api.bingx.com/openApi/swap/v2/quote/fundingRate?symbol=" + b + "-USDT&limit=1000", v,
                     err))
            return false;
        const auto& d = v["data"];
        if (!d.isArray()) { err = ApiError(v); return false; }
        for (const auto& k : d.items) out.push_back({k["fundingTime"].num() / 1000.0, k["fundingRate"].num()});
    } else if (ex == EX_GATE) {
        if (!GetJson("https://api.gateio.ws/api/v4/futures/usdt/funding_rate?contract=" + b + "_USDT&limit=1000", v,
                     err))
            return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        for (const auto& k : v.items) out.push_back({k["t"].num(), k["r"].num()});
    } else if (const BnHost* bn = BnLike(ex)) {
        if (!GetJson(std::string(bn->fut) + "/fundingRate?symbol=" + b + "USDT&limit=1000", v, err)) return false;
        if (!v.isArray()) { err = ApiError(v); return false; }
        for (const auto& k : v.items) out.push_back({k["fundingTime"].num() / 1000.0, k["fundingRate"].num()});
    } else if (ex == EX_OKX) {
        // по 100 выплат за запрос, новые первыми — берём до трёх страниц
        std::string after;
        for (int page = 0; page < 3; ++page) {
            std::string url = "https://www.okx.com/api/v5/public/funding-rate-history?instId=" + b + "-USDT-SWAP&limit=100" +
                              (after.empty() ? "" : "&after=" + after);
            if (!OkxData(url, v, err)) {
                if (out.empty()) return false;
                err.clear();
                break;
            }
            const auto& d = v["data"];
            if (d.items.empty()) break;
            for (const auto& k : d.items) {
                double r = k["realizedRate"].str().empty() ? k["fundingRate"].num() : k["realizedRate"].num();
                out.push_back({k["fundingTime"].num() / 1000.0, r});
            }
            after = d.items.back()["fundingTime"].str();
            if (d.items.size() < 100) break;
        }
    } else {
        if (!GetJson("https://api.bybit.com/v5/market/funding/history?category=linear&symbol=" + b + "USDT&limit=200", v,
                     err))
            return false;
        const auto& list = v["result"]["list"];
        if (!list.isArray()) { err = ApiError(v); return false; }
        for (const auto& k : list.items)
            out.push_back({k["fundingRateTimestamp"].num() / 1000.0, k["fundingRate"].num()});
    }
    out.erase(std::remove_if(out.begin(), out.end(), [](const FundingPoint& p) { return p.t <= 0; }), out.end());
    std::sort(out.begin(), out.end(), [](const FundingPoint& a, const FundingPoint& c) { return a.t < c.t; });
    if (out.empty()) {
        err = "история фандинга пуста";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- стакан (спот)
static void ReadLevels(const json::Value& arr, std::vector<std::pair<double, double>>& out) {
    out.clear();
    if (!arr.isArray()) return;
    for (const auto& l : arr.items) {
        double p = l.at(0).num(), q = l.at(1).num();
        if (p > 0 && q > 0) out.emplace_back(p, q);
    }
}

bool FetchBook(int ex, const std::string& base, int depth, Book& out, std::string& err) {
    out = Book();
    json::Value v;
    std::string b = UrlEncode(base);
    if (!ExHasSpot(ex)) {
        err = "у этой биржи в программе только фьючерсы — стаканов спота нет";
        return false;
    }
    if (ex == EX_MEXC) {
        if (!GetJson(std::string(kMexcSpot) + "/depth?symbol=" + b + "USDT&limit=" + std::to_string(depth), v, err))
            return false;
        if (!v.isObject() || !v.has("bids")) { err = ApiError(v); return false; }
        ReadLevels(v["bids"], out.bids);
        ReadLevels(v["asks"], out.asks);
    } else if (ex == EX_BINGX) {
        if (!GetJson("https://open-api.bingx.com/openApi/spot/v1/market/depth?symbol=" + b + "-USDT&limit=" +
                         std::to_string(depth),
                     v, err))
            return false;
        const auto& d = v["data"];
        if (!d.isObject()) { err = ApiError(v); return false; }
        ReadLevels(d["bids"], out.bids);
        ReadLevels(d["asks"], out.asks);
    } else if (ex == EX_GATE) {
        if (!GetJson("https://api.gateio.ws/api/v4/spot/order_book?currency_pair=" + b + "_USDT&limit=" +
                         std::to_string(depth),
                     v, err))
            return false;
        if (!v.isObject() || !v.has("bids")) { err = ApiError(v); return false; }
        ReadLevels(v["bids"], out.bids);
        ReadLevels(v["asks"], out.asks);
    } else if (const BnHost* bn = BnLike(ex)) {
        int lim = 5;  // Binance и AsterDex принимают только 5, 10, 20, 50, 100, 500…
        for (int l : {5, 10, 20, 50, 100, 500})
            if (l >= depth) {
                lim = l;
                break;
            }
        if (!GetJson(std::string(bn->spot) + "/depth?symbol=" + b + "USDT&limit=" + std::to_string(lim), v, err))
            return false;
        if (!v.isObject() || !v.has("bids")) { err = ApiError(v); return false; }
        ReadLevels(v["bids"], out.bids);
        ReadLevels(v["asks"], out.asks);
    } else if (ex == EX_OKX) {
        if (!OkxData("https://www.okx.com/api/v5/market/books?instId=" + b + "-USDT&sz=" + std::to_string(depth), v, err))
            return false;
        const auto& d = v["data"];
        if (d.items.empty()) { err = ApiError(v); return false; }
        ReadLevels(d.at(0)["bids"], out.bids);  // [цена, количество, 0, число заявок]
        ReadLevels(d.at(0)["asks"], out.asks);
    } else {
        if (!GetJson("https://api.bybit.com/v5/market/orderbook?category=spot&symbol=" + b + "USDT&limit=" +
                         std::to_string(depth),
                     v, err))
            return false;
        const auto& r = v["result"];
        if (!r.isObject()) { err = ApiError(v); return false; }
        ReadLevels(r["b"], out.bids);
        ReadLevels(r["a"], out.asks);
    }
    // Единый порядок: покупки от дорогих к дешёвым, продажи от дешёвых к дорогим
    std::sort(out.bids.begin(), out.bids.end(), [](auto& a, auto& b2) { return a.first > b2.first; });
    std::sort(out.asks.begin(), out.asks.end(), [](auto& a, auto& b2) { return a.first < b2.first; });
    if ((int)out.bids.size() > depth) out.bids.resize(depth);
    if ((int)out.asks.size() > depth) out.asks.resize(depth);
    return true;
}
