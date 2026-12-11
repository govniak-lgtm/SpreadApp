// Сеть и публичные API бирж (BingX, Gate, Bybit, Binance, OKX, AsterDex, Hyperliquid, MEXC). Ключи API не нужны.
#pragma once
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// GET- и POST-запросы (тело POST — JSON). При ошибке возвращают пустую строку и заполняют err (UTF-8).
std::string HttpGet(const std::string& url, std::string& err);
std::string HttpPost(const std::string& url, const std::string& body, std::string& err);
// То же, но с дополнительными заголовками (по одному "Имя: значение\r\n") — для подписанных запросов к API.
// При HTTP-ошибке тело всё равно возвращается: биржи объясняют причину в JSON. status — код ответа.
std::string HttpSigned(const wchar_t* method, const std::string& url, const std::string& headers,
                       const std::string& body, std::string& err, int* status = nullptr);

// Номера бирж записаны в файлах истории — новые биржи добавлять только в конец.
enum {
    EX_BINGX = 0,
    EX_GATE = 1,
    EX_BYBIT = 2,
    EX_BINANCE = 3,
    EX_OKX = 4,
    EX_ASTER = 5,
    EX_HYPER = 6,
    EX_MEXC = 7,
    EX_COUNT = 8
};
const wchar_t* ExName(int ex);
// Есть ли у биржи спот в программе. У Hyperliquid подключены только бессрочные фьючерсы:
// в его API для спота нет лучших цен стакана, без них честный спред не посчитать.
inline bool ExHasSpot(int ex) { return ex != EX_HYPER; }

// Лучшие цены по монете. vol — объём за 24ч в USDT.
struct Quote {
    double bid = 0, ask = 0, last = 0, vol = 0;
};
// ключ — монета (BTC, ETH, ...), все пары к USDT
using Market = std::unordered_map<std::string, Quote>;

bool FetchSpot(int ex, Market& out, std::string& err);
bool FetchFutures(int ex, Market& out, std::string& err);

struct FundingRow {
    std::string base;
    double rate = 0;        // доля (0.001 = 0.1%)
    double intervalH = 8;   // как часто платится, часов
    long long nextMs = 0;   // время следующей выплаты (мс)
    double vol = 0;         // объём фьючерса за 24ч, USDT
};
bool FetchFunding(int ex, std::vector<FundingRow>& out, std::string& err);

struct Book {
    std::vector<std::pair<double, double>> bids, asks;  // (цена, количество)
};
bool FetchBook(int ex, const std::string& base, int depth, Book& out, std::string& err);

// Свеча. t — время открытия (unix, сек), v — объём в USDT.
struct Candle {
    double t = 0, o = 0, h = 0, l = 0, c = 0, v = 0;
};
// Свечи по возрастанию времени. tfMin: 1, 5, 15 или 60 минут.
bool FetchCandles(int ex, bool spot, const std::string& base, int tfMin, int limit, std::vector<Candle>& out,
                  std::string& err);

// Прошлые выплаты фандинга (фьючерс), по возрастанию времени. t — время выплаты (unix, сек), rate — доля.
struct FundingPoint {
    double t = 0, rate = 0;
};
bool FetchFundingHistory(int ex, const std::string& base, std::vector<FundingPoint>& out, std::string& err);

long long NowMs();
