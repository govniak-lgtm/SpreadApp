// Реальная торговля через приватный API бирж: рыночные ордера и балансы.
// Поддержаны BingX, Gate, Bybit, Binance, OKX, MEXC (спот и бессрочные фьючерсы USDT).
// AsterDex и Hyperliquid не подключены: у них подпись ордера кошельком (EIP-712), это отдельная работа.
#pragma once
#include <string>
#include <vector>

// Ордер в монетах (не в контрактах): перевод в контракты делается внутри по данным биржи.
struct ApiOrder {
    int ex = 0;
    bool spot = true;
    std::string base;      // BTC
    double qty = 0;        // в монетах
    bool buy = true;
    bool close = false;    // закрывающая сделка: для фьючерсов reduce-only / закрыть позицию
    double price = 0;      // для справки: оценка стоимости (нужна Gate для рыночной покупки спота)
};

struct ApiOrderResult {
    bool ok = false;
    std::string id, status, err;
    double filledQty = 0;   // сколько реально исполнено (0 — биржа не сообщила)
    double avgPrice = 0;
    std::string raw;        // ответ биржи (для журнала, без секретов)
};

struct ApiBalance {
    std::string asset;
    double free = 0, total = 0;
};

bool ApiHasKeys(int ex);
// Рыночный ордер. Блокирующий вызов (сеть), можно звать из рабочего потока.
ApiOrderResult ApiMarketOrder(const ApiOrder& o);
bool ApiBalances(int ex, std::vector<ApiBalance>& out, std::string& err);
// Человеческое имя инструмента для журнала: "Gate фьюч BTC_USDT".
std::string ApiInstrument(int ex, bool spot, const std::string& base);
