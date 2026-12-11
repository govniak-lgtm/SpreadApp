// Раздел «Симуляция арбитража»: бот понарошку входит в связки, которые находит «Арбитраж спредов»
// (покупка там, где дешевле, + продажа/шорт там, где дороже), и выходит, когда спред сходится.
// Фьючерсы можно брать с плечом — тогда считается и ликвидация. Реальные ордера не отправляются.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <iterator>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#include "arb_common.h"
#include "history.h"
#include "net.h"
#include "pages.h"
#include "pairchart.h"

namespace {

// По какому спреду считать прибыль и выход:
//  M_CUR   — текущий спред, как в сканере (bid продажи − ask покупки): закрытие лимитными ордерами по лучшим ценам;
//  M_CLOSE — спред выхода (ask продажи − bid покупки): закрытие рыночными ордерами, честнее и обычно хуже.
enum Mode { M_CUR = 0, M_CLOSE = 1 };
const double kMaint = 0.005;    // поддерживающая маржа фьючерса — 0.5% от объёма
const double kMaxLev = 100;

struct Settings {
    bool ex[EX_COUNT] = {true, true, true, true, true, true, true, true};
    bool kind[K_COUNT] = {true, true, true, false};  // Спот↔Спот не симулируем: там нужен перевод монет
    double entry = 1, maxEntry = 20, exit = 0.2, minVol = 50000, capital = 100, lev = 1, fee = 0.1, maxHoldH = 24;
    int hold = 6, maxPos = 5, interval = 3, mode = M_CUR;
};

// лучшие цены обеих сторон связки
struct Quotes {
    double buyBid = 0, buyAsk = 0, sellBid = 0, sellAsk = 0;
    bool Ok() const { return buyBid > 0 && buyAsk > 0 && sellBid > 0 && sellAsk > 0; }
    double Cur() const { return (sellBid - buyAsk) / buyAsk * 100.0; }    // текущий спред, %
    double Close() const { return (sellAsk - buyBid) / buyBid * 100.0; }  // спред выхода, %
};

struct Position {
    std::string key, base;
    int kind = 0;
    Leg buy, sell;
    double openedAt = 0, qty = 0, lev = 1, margin = 0, feePct = 0;
    double entryBuy = 0, entrySell = 0, entrySpread = 0;  // купили по ask, продали по bid
    Quotes q;                                   // последние цены (q.Ok() == false — цен ещё не было)
    double curSpread = NAN, closeSpread = NAN;  // сейчас
    double gross = 0, fees = 0, pnl = 0;        // по выбранному режиму: доход от изменения спреда, комиссии, итог
    double liqDist = NAN;                       // до ликвидации ближайшей фьючерсной стороны, доля цены
};

enum Reason { R_CONVERGED = 0, R_TIME, R_MANUAL, R_LIQ, R_COUNT };
const wchar_t* ReasonText(int r) {
    switch (r) {
        case R_CONVERGED: return L"спред сошёлся";
        case R_TIME: return L"вышло время";
        case R_LIQ: return L"ликвидация";
        default: return L"закрыта вручную";
    }
}

struct Trade {
    std::string key, base;
    int kind = 0;
    Leg buy, sell;
    double openedAt = 0, closedAt = 0, qty = 0, lev = 1, margin = 0;
    double entryBuy = 0, entrySell = 0, exitBuy = 0, exitSell = 0, entrySpread = 0, exitSpread = 0, fees = 0, pnl = 0;
    int reason = 0, mode = M_CUR;
};

// живые цены выбранной связки и связок с открытыми позициями
struct LiveQ {
    double buyAsk = 0, sellBid = 0;
    double spread = NAN;  // текущий спред, как в «Арбитраже»
};
struct BookPoint {
    long long minute;
    double spread;
};

// --- расчёты
void ExitPrices(const Quotes& q, int mode, double& xb, double& xs) {
    if (mode == M_CUR) {  // продаём лонг по ask, откупаем шорт по bid (лимитные ордера)
        xb = q.buyAsk;
        xs = q.sellBid;
    } else {  // по рынку: продаём лонг по bid, откупаем шорт по ask
        xb = q.buyBid;
        xs = q.sellAsk;
    }
}
double Gross(const Position& p, double xb, double xs) { return p.qty * (xb - p.entryBuy) + p.qty * (p.entrySell - xs); }
double Fees(const Position& p, double xb, double xs) {
    return p.feePct / 100.0 * p.qty * (p.entryBuy + p.entrySell + xb + xs);  // 4 сделки: 2 на вход, 2 на выход
}
double LongLiq(const Position& p) { return p.entryBuy * (1 - 1 / p.lev + kMaint); }    // цена ликвидации лонга
double ShortLiq(const Position& p) { return p.entrySell * (1 + 1 / p.lev - kMaint); }  // цена ликвидации шорта

// Сколько цене осталось пройти до ликвидации ближайшей фьючерсной стороны (доля; ≤ 0 — ликвидирована).
// leg: 0 — сторона покупки (лонг), 1 — сторона продажи (шорт). Ликвидация считается по средней цене bid/ask.
double LiqDist(const Position& p, const Quotes& q, int* leg = nullptr) {
    double best = NAN;
    if (!p.buy.spot) {
        double mid = (q.buyBid + q.buyAsk) / 2;
        best = (mid - LongLiq(p)) / mid;
        if (leg) *leg = 0;
    }
    if (!p.sell.spot) {
        double mid = (q.sellBid + q.sellAsk) / 2;
        double d = (ShortLiq(p) - mid) / mid;
        if (std::isnan(best) || d < best) {
            best = d;
            if (leg) *leg = 1;
        }
    }
    return best;
}

void Mark(Position& p, const Quotes& q, int mode) {
    p.q = q;
    p.curSpread = q.Cur();
    p.closeSpread = q.Close();
    double xb, xs;
    ExitPrices(q, mode, xb, xs);
    p.gross = Gross(p, xb, xs);
    p.fees = Fees(p, xb, xs);
    p.pnl = p.gross - p.fees;
    p.liqDist = LiqDist(p, q);
}

Trade CloseTrade(const Position& p, int reason, int mode, double now) {
    Trade t;
    t.key = p.key;
    t.base = p.base;
    t.kind = p.kind;
    t.buy = p.buy;
    t.sell = p.sell;
    t.openedAt = p.openedAt;
    t.closedAt = now;
    t.qty = p.qty;
    t.lev = p.lev;
    t.margin = p.margin;
    t.entryBuy = p.entryBuy;
    t.entrySell = p.entrySell;
    t.entrySpread = p.entrySpread;
    t.reason = reason;
    t.mode = mode;
    double gross;
    if (reason == R_LIQ) {
        // ликвидированная сторона теряет всю свою маржу, вторую сторону закрываем по рынку
        int leg = 0;
        LiqDist(p, p.q, &leg);
        if (leg == 0) {
            t.exitBuy = LongLiq(p);
            t.exitSell = p.q.sellAsk;
            gross = -p.qty * p.entryBuy / p.lev + p.qty * (p.entrySell - t.exitSell);
            t.fees = p.feePct / 100.0 * p.qty * (p.entryBuy + p.entrySell + t.exitSell);
        } else {
            t.exitSell = ShortLiq(p);
            t.exitBuy = p.q.buyBid;
            gross = -p.qty * p.entrySell / p.lev + p.qty * (t.exitBuy - p.entryBuy);
            t.fees = p.feePct / 100.0 * p.qty * (p.entryBuy + p.entrySell + t.exitBuy);
        }
        t.exitSpread = p.q.Close();
    } else {
        // если цен так и не было (биржа не отвечала) — закрываем по ценам входа, остаются только комиссии
        if (p.q.Ok()) {
            ExitPrices(p.q, mode, t.exitBuy, t.exitSell);
            t.exitSpread = mode == M_CUR ? p.q.Cur() : p.q.Close();
        } else {
            t.exitBuy = p.entryBuy;
            t.exitSell = p.entrySell;
            t.exitSpread = p.entrySpread;
        }
        gross = Gross(p, t.exitBuy, t.exitSell);
        t.fees = Fees(p, t.exitBuy, t.exitSell);
    }
    t.pnl = gross - t.fees;
    return t;
}

const size_t kTradesMax = 5000;
const double kPauseSec = 300;  // после выхода из связки не входим в неё снова 5 минут

class Engine {
public:
    std::mutex mx;
    Settings settings;               // всё ниже — под mx
    std::vector<Position> positions;
    std::deque<Trade> trades;
    std::vector<std::wstring> newLog;
    std::wstring status, errors;
    bool warn = false;               // неправильные настройки (строка статуса жёлтая)
    bool dirty = false;              // позиции или сделки изменились — надо сохранить
    std::string watchKey;            // выбранная в таблице связка
    std::set<std::string> closeReq;  // «Закрыть выбранную»
    std::unordered_map<std::string, double> coinExit;   // свой порог выхода для монеты, % (вместо общего)
    std::unordered_map<std::string, double> coinEntry;  // свой порог входа для монеты, % (вместо общего)
    std::unordered_map<std::string, LiveQ> live;
    std::unordered_map<std::string, std::deque<BookPoint>> book;

    bool Running() const { return running_; }
    void Start(HWND notify) {
        notify_ = notify;
        running_ = true;
        int gen = ++gen_;
        std::thread([this, gen] { Loop(gen); }).detach();
    }
    void Stop() {
        running_ = false;
        ++gen_;
    }
    // под mx
    void AddTrade(const Trade& t) {
        trades.push_back(t);
        while (trades.size() > kTradesMax) trades.pop_front();
        dirty = true;
    }

private:
    std::atomic<bool> running_{false};
    std::atomic<int> gen_{0};
    HWND notify_ = nullptr;
    std::unordered_map<std::string, double> since_;  // с какого момента связка подряд проходит фильтр (поток движка)
    std::unordered_map<std::string, double> pause_;  // после выхода связку не берём снова до этого времени (под mx)

    void Log(const std::wstring& s) { newLog.push_back(FmtTime(NowMs() / 1000.0) + L"  " + s); }

    void Loop(int gen) {
        while (gen_ == gen) {
            Cycle(gen);
            int interval;
            {
                std::lock_guard<std::mutex> lk(mx);
                interval = std::max(1, settings.interval);
            }
            for (int i = 0; i < interval * 10 && gen_ == gen; ++i) Sleep(100);
        }
    }

    static bool GetQuotes(const Snapshot& snap, Leg b, Leg s, const std::string& base, Quotes& q) {
        const Quote* qb = snap.Find(b, base);
        const Quote* qs = snap.Find(s, base);
        if (!qb || !qs) return false;
        q.buyBid = qb->bid;
        q.buyAsk = qb->ask;
        q.sellBid = qs->bid;
        q.sellAsk = qs->ask;
        return q.Ok();
    }

    void Cycle(int gen) {
        Settings s;
        std::unordered_map<std::string, double> coinExitCopy, coinEntryCopy;
        bool need[EX_COUNT];
        bool needSpot, needFut;
        {
            std::lock_guard<std::mutex> lk(mx);
            s = settings;
            coinExitCopy = coinExit;
            coinEntryCopy = coinEntry;
            s.kind[K_SS] = false;
            needSpot = s.kind[K_SAME_SF] || s.kind[K_CROSS_SF];
            needFut = s.kind[K_SAME_SF] || s.kind[K_CROSS_SF] || s.kind[K_FF];
            for (int e = 0; e < EX_COUNT; ++e) need[e] = s.ex[e];
            // цены открытых позиций и выбранной связки нужны, даже если их биржа выключена в фильтре
            auto use = [&](Leg l) {
                need[l.ex] = true;
                (l.spot ? needSpot : needFut) = true;
            };
            for (auto& p : positions) {
                use(p.buy);
                use(p.sell);
            }
            int k;
            Leg b, sl;
            std::string base;
            if (ParseKey(watchKey, k, b, sl, base)) {
                use(b);
                use(sl);
            }
        }
        Snapshot snap;
        FetchSnapshot(need, needSpot, needFut, snap);
        if (gen_ != gen) return;
        double now = NowMs() / 1000.0;

        // кандидаты на вход
        struct Cand {
            std::string key, base;
            int kind;
            Leg buy, sell;
            Quotes q;
            double spread;
        };
        // свои пороги монет (если не заданы — общие)
        auto exitFor = [&](const std::string& base) {
            auto it = coinExitCopy.find(base);
            return it != coinExitCopy.end() ? it->second : s.exit;
        };
        auto entryFor = [&](const std::string& base) {
            auto it = coinEntryCopy.find(base);
            return it != coinEntryCopy.end() ? it->second : s.entry;
        };

        std::vector<Cand> cands;
        std::unordered_map<std::string, double> since;
        ForEachPair(snap, s.ex, s.kind, [&](int kind, Leg b, Leg sl, const std::string& base) {
            Quotes q;
            if (!GetQuotes(snap, b, sl, base, q)) return;
            double sp = q.Cur();
            const Quote* qb = snap.Find(b, base);
            const Quote* qs = snap.Find(sl, base);
            if (sp < entryFor(base) || sp > s.maxEntry || std::min(qb->vol, qs->vol) < s.minVol) return;
            std::string key = MakeKey(kind, b, sl, base);
            auto it = since_.find(key);
            since[key] = it != since_.end() ? it->second : now;
            cands.push_back({key, base, kind, b, sl, q, sp});
        });
        since_.swap(since);
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.spread > b.spread; });

        std::lock_guard<std::mutex> lk(mx);
        // 1. Открытые позиции: пересчёт по текущим ценам, ликвидация и выход
        for (size_t i = 0; i < positions.size();) {
            Position& p = positions[i];
            Quotes q;
            bool priced = GetQuotes(snap, p.buy, p.sell, p.base, q);
            if (priced) Mark(p, q, s.mode);
            double exitSpread = s.mode == M_CUR ? p.curSpread : p.closeSpread;
            int reason = -1;
            if (priced && !std::isnan(p.liqDist) && p.liqDist <= 0) reason = R_LIQ;
            else if (closeReq.count(p.key)) reason = R_MANUAL;
            else if (priced && exitSpread <= exitFor(p.base)) reason = R_CONVERGED;
            else if (s.maxHoldH > 0 && now - p.openedAt >= s.maxHoldH * 3600) reason = R_TIME;
            if (reason < 0) {
                ++i;
                continue;
            }
            Trade t = CloseTrade(p, reason, s.mode, now);
            AddTrade(t);
            Log(Fmt(L"ВЫХОД %ls (%ls): спред %.2f%% → %.2f%%. Итог %+.2f$ (%+.1f%% на маржу %.2f$) за %ls.",
                    W(p.base).c_str(), ReasonText(reason), t.entrySpread, t.exitSpread, t.pnl,
                    t.pnl / std::max(1e-9, t.margin) * 100.0, t.margin, FmtDuration(now - p.openedAt).c_str()));
            pause_[p.key] = now + kPauseSec;
            positions.erase(positions.begin() + i);
            dirty = true;
        }
        closeReq.clear();
        for (auto it = pause_.begin(); it != pause_.end();) it = it->second < now ? pause_.erase(it) : std::next(it);

        // 2. Новые входы: самые большие спреды, которые держатся не меньше s.hold секунд.
        // Если порог выхода монеты не ниже её порога входа, бот входил бы и сразу выходил — такие монеты не торгуем.
        bool canEnter = s.exit < s.entry;  // для монет без своих порогов
        double lev = std::max(1.0, std::min(kMaxLev, s.lev));
        for (auto& c : cands) {
            if ((int)positions.size() >= s.maxPos) break;
            if (now - since_[c.key] < s.hold || pause_.count(c.key)) continue;
            if (exitFor(c.base) >= entryFor(c.base)) continue;
            bool busy = false;
            for (auto& p : positions)
                if (p.base == c.base) busy = true;  // одна позиция на монету
            if (busy) continue;
            Position p;
            p.key = c.key;
            p.base = c.base;
            p.kind = c.kind;
            p.buy = c.buy;
            p.sell = c.sell;
            p.openedAt = now;
            p.lev = lev;
            p.feePct = s.fee;
            p.entryBuy = c.q.buyAsk;
            p.entrySell = c.q.sellBid;
            p.entrySpread = c.spread;
            // своих денег = маржа обеих сторон: спот — полная стоимость, фьючерс — стоимость / плечо
            double perCoin = p.entryBuy * (p.buy.spot ? 1 : 1 / lev) + p.entrySell * (p.sell.spot ? 1 : 1 / lev);
            p.qty = s.capital / perCoin;
            p.margin = s.capital;
            Mark(p, c.q, s.mode);
            positions.push_back(p);
            dirty = true;
            Log(Fmt(L"ВХОД %ls: %ls по %ls + %ls по %ls. Спред %.2f%%, объём %.2f$ на сторону, маржа %.2f$, плечо %gx.",
                    W(c.base).c_str(), BuyAction(c.buy).c_str(), FmtPrice(p.entryBuy).c_str(),
                    SellAction(c.sell).c_str(), FmtPrice(p.entrySell).c_str(), c.spread, p.qty * p.entryBuy,
                    p.margin, lev));
        }

        // 3. Живые цены и запись спреда по стакану (раз в минуту) для открытых позиций и выбранной связки
        std::set<std::string> keys;
        for (auto& p : positions) keys.insert(p.key);
        if (!watchKey.empty()) keys.insert(watchKey);
        long long minute = (long long)std::floor(now / 60) * 60;
        for (auto& key : keys) {
            int k;
            Leg b, sl;
            std::string base;
            Quotes q;
            if (!ParseKey(key, k, b, sl, base) || !GetQuotes(snap, b, sl, base, q)) continue;
            LiveQ lq;
            lq.buyAsk = q.buyAsk;
            lq.sellBid = q.sellBid;
            lq.spread = q.Cur();
            live[key] = lq;
            auto& bk = book[key];
            if (!bk.empty() && bk.back().minute == minute) bk.back().spread = lq.spread;
            else bk.push_back({minute, lq.spread});
            while (bk.size() > 3 * 24 * 60) bk.pop_front();
        }
        for (auto it = live.begin(); it != live.end();) it = keys.count(it->first) ? std::next(it) : live.erase(it);
        for (auto it = book.begin(); it != book.end();) {
            bool stale = !keys.count(it->first) && (it->second.empty() || it->second.back().minute < now - 86400);
            it = stale ? book.erase(it) : std::next(it);
        }

        errors = snap.Errors();
        double open = 0;
        for (auto& p : positions) open += p.pnl;
        status = Fmt(L"Обновлено в %ls  ·  подходящих связок: %d  ·  открыто %d/%d  ·  в открытых %+.2f$",
                     FmtTime(now).c_str(), (int)cands.size(), (int)positions.size(), s.maxPos, open);
        warn = !canEnter;
        if (warn)
            status += L"  ·  Общий порог выхода должен быть меньше порога входа — входы отключены (кроме монет со своими "
                      L"порогами).";
        PostMessageW(notify_, WM_APP_ARBSIM, 0, 0);
    }
};

enum {
    ID_START = 500,
    ID_RESET,
    ID_EX0 = 502,                  // по одной на биржу
    ID_KIND0 = ID_EX0 + EX_COUNT,  // три вида связок
    ID_FIELD0 = ID_KIND0 + 3,  // поля настроек — сразу после галочек
    ID_MODE = 525,
    ID_COINEXIT,  // поле «свой порог выхода для монеты»
    ID_SETEXIT,   // «Задать»
    ID_CLREXIT,   // «Общий»
    ID_COINNAME,  // поле «Монета»
    ID_COINENTRY, // поле «свой порог входа для монеты»
    ID_OPEN = 540,
    ID_TRADES,
    ID_LOG,
    ID_CHART,
    ID_TF,
    ID_LIGHT,
    ID_RULES,
    ID_VNOW = 550,
    ID_VHIST,
    ID_HCLEAR,
    ID_CLOSE,
    ID_VRULES,
};
enum { V_OPEN = 0, V_HIST, V_RULES };  // что показано в таблице

// поля настроек: подпись перед, ключ в ini, значение по умолчанию, ширина, подпись после, с новой строки
struct Field {
    const wchar_t* before;
    const wchar_t* ini;
    const wchar_t* def;
    int w;
    const wchar_t* after;
    bool newRow;
};
enum { F_ENTRY, F_MAXENTRY, F_HOLD, F_VOL, F_EXIT, F_MAXHOLD, F_CAPITAL, F_LEV, F_MAXPOS, F_FEE, F_INT, F_COUNT };
static_assert(ID_FIELD0 + F_COUNT <= ID_MODE, "номера галочек бирж и полей настроек налезают друг на друга");
const Field kFields[F_COUNT] = {
    {L"Входить при спреде от", L"entry", L"1", 56, L"% до", true},
    {nullptr, L"maxEntry", L"20", 56, L"%", false},
    {L"держится от", L"hold", L"6", 48, L"сек", false},
    {L"объём 24ч от $", L"minVolume", L"50000", 90, nullptr, false},
    {L"Выходить при спреде", L"exit", L"0.2", 56, L"%", true},
    {L"держать не дольше", L"maxHold", L"24", 48, L"ч", false},
    {L"Своих денег на сделку $", L"capital", L"100", 70, nullptr, true},
    {L"плечо фьючерсов", L"leverage", L"1", 44, L"x", false},
    {L"макс. позиций", L"maxPositions", L"5", 44, nullptr, false},
    {L"комиссия за сделку", L"fee", L"0.1", 56, L"%", false},
    {L"обновлять каждые", L"interval", L"3", 44, L"сек", false},
};
const int kKinds[] = {K_SAME_SF, K_CROSS_SF, K_FF};
const int kTf[] = {1, 5, 15, 60};

const char* kTradesHeader =
    "opened,closed,coin,kind,buy,sell,notional_usd,qty,entry_buy,entry_sell,exit_buy,exit_sell,entry_spread_pct,"
    "exit_spread_pct,fees_usd,pnl_usd,reason,leverage,margin_usd,mode";
const char* kOpenHeader =
    "opened,coin,kind,buy,sell,notional_usd,qty,entry_buy,entry_sell,entry_spread_pct,fee_pct,leverage,margin_usd";

struct ChartLoad {
    std::string key;
    int tf = 5;
    std::vector<Candle> buy, sell;
    std::string errB, errS;
};

std::wstring Lev(double lev) { return Fmt(L"%gx", lev); }
std::wstring PairText(Leg b, Leg s) { return LegName(b) + L" → " + LegName(s); }

class ArbSimPage : public Page {
public:
    const wchar_t* Name() override { return L"Симуляция арбитража"; }

    void Create() override {
        title_ = MakeLabel(hwnd, L"Симуляция арбитража", col::text, g_fontTitle);
        hint_ = MakeLabel(hwnd,
                          L"Бот понарошку торгует связки из «Арбитража»: покупает там, где дешевле, и продаёт/шортит там, "
                          L"где дороже. Прибыль и выход считаются по текущему спреду (как в сканере) или по спреду выхода "
                          L"(закрытие по рынку). Фьючерсы можно брать с плечом — тогда считается и ликвидация.",
                          col::muted, g_font, 0, true);
        start_ = MakeButton(hwnd, ID_START, L"▶  Запустить", BTN_PRIMARY);
        reset_ = MakeButton(hwnd, ID_RESET, L"Сбросить", BTN_NORMAL);

        lblEx_ = MakeLabel(hwnd, L"Биржи:", col::muted);
        for (int e = 0; e < EX_COUNT; ++e) ex_[e] = MakeToggle(hwnd, ID_EX0 + e, ExName(e), true);
        lblKind_ = MakeLabel(hwnd, L"Связки:", col::muted);
        kind_[0] = MakeToggle(hwnd, ID_KIND0 + 0, L"Спот→Фьюч (1 биржа)", true);
        kind_[1] = MakeToggle(hwnd, ID_KIND0 + 1, L"Спот→Фьюч (2 биржи)", true);
        kind_[2] = MakeToggle(hwnd, ID_KIND0 + 2, L"Фьюч↔Фьюч", true);
        for (int i = 0; i < F_COUNT; ++i) {
            const Field& f = kFields[i];
            before_[i] = f.before ? MakeLabel(hwnd, f.before, col::muted) : nullptr;
            edit_[i] = MakeEdit(hwnd, ID_FIELD0 + i, f.def);
            after_[i] = f.after ? MakeLabel(hwnd, f.after, col::muted) : nullptr;
        }
        lblMode_ = MakeLabel(hwnd, L"прибыль и выход считать по", col::muted);
        mode_ = MakeCombo(hwnd, ID_MODE);
        SendMessageW(mode_, CB_ADDSTRING, 0, (LPARAM)L"текущему спреду (лимитные ордера)");
        SendMessageW(mode_, CB_ADDSTRING, 0, (LPARAM)L"спреду выхода (по рынку)");
        SendMessageW(mode_, CB_SETCURSEL, M_CUR, 0);

        vnow_ = MakeButton(hwnd, ID_VNOW, L"Открытые", BTN_PRIMARY);
        vhist_ = MakeButton(hwnd, ID_VHIST, L"История сделок", BTN_NORMAL);
        vrules_ = MakeButton(hwnd, ID_VRULES, L"Пороги монет", BTN_NORMAL);
        hinfo_ = MakeLabel(hwnd, L"", col::muted);
        close_ = MakeButton(hwnd, ID_CLOSE, L"Закрыть выбранную", BTN_NORMAL);
        hclear_ = MakeButton(hwnd, ID_HCLEAR, L"Очистить историю", BTN_NORMAL);
        ShowWindow(hclear_, SW_HIDE);

        open_ = MakeList(hwnd, ID_OPEN,
                         {{L"Монета", 76, false},
                          {L"Связка", 186, false},
                          {L"Спред входа", 112, true},
                          {L"Спред сейчас", 120, true},
                          {L"Спред выхода", 126, true},
                          {L"Выйти при", 100, true},
                          {L"Прибыль, $", 104, true},
                          {L"На маржу", 96, true},
                          {L"До ликвид.", 100, true},
                          {L"В сделке", 108, true}},
                         &openModel_);
        openModel_.sortCol = 9;
        openModel_.sortDesc = false;
        trades_ = MakeList(hwnd, ID_TRADES,
                           {{L"Монета", 80, false},
                            {L"Связка", 196, false},
                            {L"Плечо", 64, true},
                            {L"Спред входа", 118, true},
                            {L"Спред выхода", 126, true},
                            {L"Открыта", 104, true},
                            {L"Длилась", 100, true},
                            {L"Причина", 130, false},
                            {L"Итог, $", 96, true},
                            {L"На маржу", 100, true}},
                           &tradeModel_);
        tradeModel_.sortCol = 5;
        ShowWindow(trades_, SW_HIDE);
        rules_ = MakeList(hwnd, ID_RULES,
                          {{L"Монета", 110, false},
                           {L"Входить при спреде от", 190, true},
                           {L"Выходить при спреде", 190, true},
                           {L"Открытая позиция", 300, false},
                           {L"Спред сейчас", 130, true},
                           {L"Прибыль, $", 120, true}},
                          &ruleModel_);
        ruleModel_.sortCol = 0;
        ruleModel_.sortDesc = false;
        ShowWindow(rules_, SW_HIDE);

        sum_ = MakeLabel(hwnd, L"", col::text, g_font, 0, true);
        capCalc_ = MakeLabel(hwnd, L"Расчёт по выбранной", col::text, g_fontBold);
        calc_ = MakeLabel(hwnd, L"", col::text, g_font, 0, true);
        // свои пороги для отдельной монеты
        lblCoin_ = MakeLabel(hwnd, L"Монета", col::muted);
        coinName_ = MakeEdit(hwnd, ID_COINNAME, L"");
        lblCoinEntry_ = MakeLabel(hwnd, L"вход, %", col::muted);
        coinEntry_ = MakeEdit(hwnd, ID_COINENTRY, L"");
        lblCoinExit_ = MakeLabel(hwnd, L"выход, %", col::muted);
        coinExit_ = MakeEdit(hwnd, ID_COINEXIT, L"");
        setExit_ = MakeButton(hwnd, ID_SETEXIT, L"Задать", BTN_NORMAL);
        clrExit_ = MakeButton(hwnd, ID_CLREXIT, L"Общий", BTN_NORMAL);
        coinHint_ = MakeLabel(hwnd, L"", col::muted);
        cap3_ = MakeLabel(hwnd, L"Журнал", col::text, g_fontBold);
        log_ = MakeMemo(hwnd, ID_LOG);

        lblChart_ = MakeLabel(hwnd, L"График:", col::muted);
        tf_ = MakeCombo(hwnd, ID_TF);
        for (const wchar_t* s : {L"1 минута", L"5 минут", L"15 минут", L"1 час"})
            SendMessageW(tf_, CB_ADDSTRING, 0, (LPARAM)s);
        SendMessageW(tf_, CB_SETCURSEL, 1, 0);
        light_ = MakeToggle(hwnd, ID_LIGHT, L"Светлый фон", false);
        cstat_ = MakeLabel(hwnd, L"", col::muted);
        chart_ = MakePairChart(hwnd, ID_CHART);
        status_ = MakeLabel(hwnd, L"Нажми «Запустить» — бот начнёт искать связки и «торговать» ими понарошку.", col::muted);
        UpdateSummary();
        UpdateChart();
    }

    void Layout(int w, int h) override {
        int pad = S(20);
        int bw = S(150), rw = S(110);
        MoveWindow(title_, pad, S(14), w - 2 * pad - bw - rw - S(10), S(36), TRUE);
        MoveWindow(reset_, w - pad - bw - rw - S(10), S(14), rw, S(38), TRUE);
        MoveWindow(start_, w - pad - bw, S(14), bw, S(38), TRUE);
        MoveWindow(hint_, pad, S(54), w - 2 * pad, S(40), TRUE);

        Flow f(pad, S(100), w - pad);
        f.Add(lblEx_);
        for (int e = 0; e < EX_COUNT; ++e) f.Add(ex_[e], -1, e == EX_COUNT - 1 ? S(18) : 0);
        f.KeepTogether({lblKind_, kind_[0], kind_[1], kind_[2]});  // «Связки» не разрываем
        f.Add(lblKind_);
        for (HWND k : kind_) f.Add(k);
        for (int i = 0; i < F_COUNT; ++i) {
            if (kFields[i].newRow) f.NewLine();
            if (before_[i]) f.Add(before_[i]);
            f.Add(edit_[i], S(kFields[i].w), after_[i] ? 0 : S(14));
            if (after_[i]) f.Add(after_[i], -1, S(14));
            if (i == F_EXIT) {
                f.Add(lblMode_);
                f.Add(mode_, S(260), S(14));
            }
        }

        int y = f.Bottom() + S(10);
        int segH = S(30), segW = S(150), clearW = S(170);
        MoveWindow(vnow_, pad, y, segW, segH, TRUE);
        MoveWindow(vhist_, pad + segW + S(4), y, S(170), segH, TRUE);
        MoveWindow(vrules_, pad + segW + S(178), y, S(170), segH, TRUE);
        int ix = pad + segW + S(348) + S(18);
        MoveWindow(hinfo_, ix, y + S(6), std::max(S(50), w - pad - clearW - S(12) - ix), S(20), TRUE);
        MoveWindow(hclear_, w - pad - clearW, y, clearW, segH, TRUE);
        MoveWindow(close_, w - pad - clearW, y, clearW, segH, TRUE);
        y += segH + S(6);

        int statusH = S(24);
        int bottom = h - statusH - S(12);
        int avail = std::max(S(340), bottom - y);
        int listH = avail * 32 / 100;
        MoveWindow(open_, pad, y, w - 2 * pad, listH, TRUE);
        MoveWindow(trades_, pad, y, w - 2 * pad, listH, TRUE);
        MoveWindow(rules_, pad, y, w - 2 * pad, listH, TRUE);
        y += listH + S(8);
        int leftW = std::max((w - 2 * pad) * 35 / 100, S(412));  // поля порогов монеты должны помещаться
        int sumH = S(62), capH = S(24), calcH = S(100);
        MoveWindow(sum_, pad, y, leftW, sumH, TRUE);
        int cy0 = y + sumH + S(4);
        MoveWindow(capCalc_, pad, cy0, leftW, capH, TRUE);
        MoveWindow(calc_, pad, cy0 + capH, leftW, calcH, TRUE);
        // свои пороги входа и выхода для монеты (две строки, без переноса)
        int ey = cy0 + capH + calcH + S(2);
        Flow e(pad, ey, pad + leftW + S(400));
        e.Add(lblCoin_);
        e.Add(coinName_, S(92));
        e.Add(lblCoinEntry_);
        e.Add(coinEntry_, S(60));
        e.Add(lblCoinExit_);
        e.Add(coinExit_, S(60));
        Flow e2(pad, e.Bottom() + S(4), pad + leftW + S(400));
        e2.Add(setExit_, S(80));
        e2.Add(clrExit_, S(80), S(6));
        e2.Add(coinHint_, std::max(S(60), pad + leftW - e2.x));
        int capY = e2.Bottom() + S(6);
        MoveWindow(cap3_, pad, capY, leftW, capH, TRUE);
        int ly = capY + capH;
        MoveWindow(log_, pad, ly, leftW, std::max(S(40), bottom - ly), TRUE);

        int rx = pad + leftW + S(12);
        Flow g(rx, y, w - pad);
        g.Add(lblChart_);
        g.Add(tf_, S(110), S(14));
        g.Add(light_, -1, S(14));
        g.Add(cstat_, std::max(S(100), w - pad - g.x));
        int cy = g.Bottom() + S(4);
        MoveWindow(chart_, rx, cy, w - pad - rx, std::max(S(160), bottom - cy), TRUE);
        MoveWindow(status_, pad, h - statusH - S(8), w - 2 * pad, statusH, TRUE);
    }

    void OnCommand(int id, int code, HWND) override {
        if (id == ID_START && code == BN_CLICKED) {
            if (eng_.Running()) {
                eng_.Stop();
                SetText(start_, L"▶  Запустить");
                SetButtonKind(start_, BTN_PRIMARY);
                SetText(status_, L"Остановлено. Открытые позиции сохранены — при запуске симуляция продолжится.");
            } else {
                Apply();
                eng_.Start(hwnd);
                AppendLog(FmtTime(NowMs() / 1000.0) +
                          Fmt(L"  Старт: вход при спреде от %.2f%%, выход при %.2f%% (%ls), %.0f$ на сделку, плечо %gx.\r\n",
                              GetNum(edit_[F_ENTRY], 1), GetNum(edit_[F_EXIT], 0.2),
                              Mode() == M_CUR ? L"по текущему спреду" : L"по спреду выхода",
                              GetNum(edit_[F_CAPITAL], 100), Leverage()));
                SetText(start_, L"■  Остановить");
                SetButtonKind(start_, BTN_DANGER);
                SetText(status_, L"Загружаю цены с бирж…");
                SetLabelColor(status_, col::muted);
            }
            RefreshNav();
            return;
        }
        if (id == ID_RESET && code == BN_CLICKED) {
            int n;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                n = (int)eng_.positions.size();
            }
            if (n > 0 && MessageBoxW(GetAncestor(hwnd, GA_ROOT),
                                     Fmt(L"Удалить %d открытых позиций без записи в историю?", n).c_str(),
                                     L"Сбросить симуляцию", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.positions.clear();
                eng_.dirty = true;
            }
            AppendLog(FmtTime(NowMs() / 1000.0) + L"  Симуляция сброшена: открытые позиции удалены.\r\n");
            SaveState(true);
            Refresh();
            return;
        }
        if ((id == ID_VNOW || id == ID_VHIST || id == ID_VRULES) && code == BN_CLICKED) {
            SetView(id == ID_VHIST ? V_HIST : id == ID_VRULES ? V_RULES : V_OPEN);
            return;
        }
        if (id == ID_COINNAME && code == EN_CHANGE && !filling_) {
            // вписали монету вручную — показываем её пороги (если они уже заданы)
            ShowCoinRule(NormCoin(GetText(coinName_)), false);
            return;
        }
        if (id == ID_CLOSE && code == BN_CLICKED) {
            std::string key = view_ != V_OPEN ? std::string() : ItemOfRow(openModel_.selectedKey);
            if (key.empty()) {
                SetText(status_, L"Выбери открытую позицию в таблице, потом нажми «Закрыть выбранную».");
                return;
            }
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.closeReq.insert(key);
            }
            SetText(status_, eng_.Running() ? L"Позиция закроется при следующем обновлении цен."
                                            : L"Позиция закроется, когда симуляция будет запущена.");
            return;
        }
        if (id == ID_HCLEAR && code == BN_CLICKED) {
            if (!AskClearHistory(hwnd, L"Симуляция арбитража")) return;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.trades.clear();
                eng_.dirty = true;
            }
            SaveState(true);
            Refresh();
            return;
        }
        if ((id == ID_SETEXIT || id == ID_CLREXIT) && code == BN_CLICKED) {
            SetCoinRule(id == ID_SETEXIT);
            return;
        }
        if (id == ID_TF && code == CBN_SELCHANGE) {
            RequestChart();
            UpdateChart();
            return;
        }
        if (id == ID_LIGHT && code == BN_CLICKED) {
            UpdateChart();
            return;
        }
        if (id == ID_MODE && code == CBN_SELCHANGE) {
            Apply();
            Remark();  // пересчитать открытые позиции по новому режиму сразу, не дожидаясь обновления цен
            Refresh();
            return;
        }
        if (((id >= ID_EX0 && id <= ID_KIND0 + 2) || (id >= ID_FIELD0 && id < ID_FIELD0 + F_COUNT)) &&
            (code == BN_CLICKED || code == EN_CHANGE)) {
            Apply();
            UpdateCoinHint();
        }
    }

    void OnSelect(int listId) override {
        if (listId == ID_RULES) {  // строка порогов — только подставляем монету в поля
            ShowCoinRule(ruleModel_.selectedKey);
            return;
        }
        ListModel* m = listId == ID_OPEN ? &openModel_ : listId == ID_TRADES ? &tradeModel_ : nullptr;
        if (!m) return;
        selRow_ = m->selectedKey;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            eng_.watchKey = ItemOfRow(selRow_);
        }
        ShowCoinRule(SelCoin());
        RequestChart();
        UpdateChart();
    }

    void OnApp(UINT msg, WPARAM wp, LPARAM) override {
        if (msg == WM_APP_CANDLES) {
            if (loader_.Take(wp, shown_)) {
                loadedAt_ = NowMs() / 1000.0;
                UpdateChart();
            }
            return;
        }
        if (msg != WM_APP_ARBSIM) return;
        std::wstring logAdd, st, errs;
        bool warn;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            for (auto& l : eng_.newLog) logAdd += l + L"\r\n";
            eng_.newLog.clear();
            st = eng_.status;
            errs = eng_.errors;
            warn = eng_.warn;
        }
        if (!logAdd.empty()) AppendLog(logAdd);
        Refresh();
        SetText(status_, errs.empty() ? st : st + L"  ·  Проблемы: " + errs);
        SetLabelColor(status_, errs.empty() && !warn ? col::muted : col::yellow);
        double now = NowMs() / 1000.0;
        if (now - lastSave_ >= 60) SaveState();
        int tf = Tf();
        double every = tf <= 1 ? 15 : tf <= 5 ? 30 : 60;
        if (!selRow_.empty() && !loader_.busy && now - lastRequest_ >= every) RequestChart();
    }

    bool IsRunning() override { return eng_.Running(); }
    void Stop() override { eng_.Stop(); }

    void Save() override {
        const wchar_t* sec = L"arbsim";
        for (int e = 0; e < EX_COUNT; ++e) IniSaveToggle(sec, (std::wstring(L"ex") + ExName(e)).c_str(), ex_[e]);
        for (int k = 0; k < 3; ++k) IniSaveToggle(sec, Fmt(L"kind%d", kKinds[k]).c_str(), kind_[k]);
        for (int i = 0; i < F_COUNT; ++i) IniSaveEdit(sec, kFields[i].ini, edit_[i]);
        IniPut(sec, L"mode", Fmt(L"%d", Mode()));
        SaveCoinRules();
        IniPut(sec, L"chartTf", Fmt(L"%d", (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0)));
        IniSaveToggle(sec, L"chartLight", light_);
        IniPut(sec, L"view", view_ == V_HIST ? L"history" : view_ == V_RULES ? L"rules" : L"now");
        SaveState(true);
    }
    void Load() override {
        const wchar_t* sec = L"arbsim";
        for (int e = 0; e < EX_COUNT; ++e) IniLoadToggle(sec, (std::wstring(L"ex") + ExName(e)).c_str(), ex_[e]);
        for (int k = 0; k < 3; ++k) IniLoadToggle(sec, Fmt(L"kind%d", kKinds[k]).c_str(), kind_[k]);
        for (int i = 0; i < F_COUNT; ++i) IniLoadEdit(sec, kFields[i].ini, edit_[i]);
        int m = _wtoi(IniGet(sec, L"mode", L"0").c_str());
        SendMessageW(mode_, CB_SETCURSEL, m == M_CLOSE ? M_CLOSE : M_CUR, 0);
        int t = _wtoi(IniGet(sec, L"chartTf", L"1").c_str());
        if (t >= 0 && t < 4) SendMessageW(tf_, CB_SETCURSEL, t, 0);
        IniLoadToggle(sec, L"chartLight", light_);
        Apply();
        LoadCoinRules();
        LoadState();
        std::wstring v = IniGet(sec, L"view", L"now");
        SetView(v == L"history" ? V_HIST : v == L"rules" ? V_RULES : V_OPEN);
        ShowCoinRule("");
    }

private:
    Engine eng_;
    ListModel openModel_, tradeModel_;
    int view_ = V_OPEN;
    double lastSave_ = 0;
    HWND title_, hint_, start_, reset_, lblEx_, ex_[EX_COUNT], lblKind_, kind_[3];
    HWND before_[F_COUNT], edit_[F_COUNT], after_[F_COUNT], lblMode_, mode_;
    HWND vnow_, vhist_, hinfo_, close_, hclear_;
    HWND open_, trades_, sum_, capCalc_, calc_, cap3_, log_, status_;
    HWND lblCoin_, coinName_, lblCoinEntry_, coinEntry_, lblCoinExit_, coinExit_, setExit_, clrExit_, coinHint_;
    HWND vrules_, rules_;
    ListModel ruleModel_;
    bool filling_ = false;  // поля монеты заполняет программа — не реагируем на их изменение
    HWND lblChart_, tf_, light_, cstat_, chart_;

    std::string selRow_;  // "<ключ связки>@<время входа>"
    BgLoader<ChartLoad> loader_;
    ChartLoad shown_;
    double loadedAt_ = 0, lastRequest_ = 0;

    int Tf() {
        int i = (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0);
        return kTf[(i >= 0 && i < 4) ? i : 1];
    }
    int Mode() { return SendMessageW(mode_, CB_GETCURSEL, 0, 0) == M_CLOSE ? M_CLOSE : M_CUR; }
    double Leverage() { return std::max(1.0, std::min(kMaxLev, GetNum(edit_[F_LEV], 1))); }

    void Apply() {
        Settings s;
        for (int e = 0; e < EX_COUNT; ++e) s.ex[e] = IsOn(ex_[e]);
        for (int k = 0; k < 3; ++k) s.kind[kKinds[k]] = IsOn(kind_[k]);
        s.kind[K_SS] = false;
        s.entry = GetNum(edit_[F_ENTRY], 1);
        s.maxEntry = GetNum(edit_[F_MAXENTRY], 20);
        s.hold = std::max(0, (int)GetNum(edit_[F_HOLD], 6));
        s.minVol = GetNum(edit_[F_VOL], 50000);
        s.exit = GetNum(edit_[F_EXIT], 0.2);
        s.maxHoldH = std::max(0.0, GetNum(edit_[F_MAXHOLD], 24));
        s.capital = std::max(1.0, GetNum(edit_[F_CAPITAL], 100));
        s.lev = Leverage();
        s.maxPos = std::max(1, (int)GetNum(edit_[F_MAXPOS], 5));
        s.fee = std::max(0.0, GetNum(edit_[F_FEE], 0.1));
        s.interval = std::max(1, (int)GetNum(edit_[F_INT], 3));
        s.mode = Mode();
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.settings = s;
    }

    // --- свой порог выхода для отдельных монет
    std::string SelCoin() {
        std::string key = ItemOfRow(selRow_), base;
        int k;
        Leg b, s;
        return ParseKey(key, k, b, s, base) ? base : std::string();
    }

    // "bp", "BP/USDT", "BPUSDT" → "BP"
    static std::string NormCoin(std::wstring s) {
        std::wstring out;
        for (wchar_t c : s)
            if (c != L' ' && c != L'\t') out += (wchar_t)towupper(c);
        for (const wchar_t* suf : {L"/USDT", L"-USDT", L"_USDT", L"USDT"}) {
            size_t n = wcslen(suf);
            if (out.size() > n && out.compare(out.size() - n, n, suf) == 0) {
                out.resize(out.size() - n);
                break;
            }
        }
        return U8(out);
    }

    // Поля «Монета / вход / выход»: подставляем монету и её свои пороги (пусто — действует общий).
    // setName = false — монету вписали руками, её поле не трогаем.
    void ShowCoinRule(const std::string& base, bool setName = true) {
        double en = NAN, ex = NAN;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            auto a = eng_.coinEntry.find(base);
            if (a != eng_.coinEntry.end()) en = a->second;
            auto b = eng_.coinExit.find(base);
            if (b != eng_.coinExit.end()) ex = b->second;
        }
        filling_ = true;
        if (setName) SetText(coinName_, W(base));
        SetText(coinEntry_, std::isnan(en) ? std::wstring() : Fmt(L"%g", en));
        SetText(coinExit_, std::isnan(ex) ? std::wstring() : Fmt(L"%g", ex));
        filling_ = false;
        UpdateCoinHint();
    }

    void UpdateCoinHint() {
        double en, ex;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            en = eng_.settings.entry;
            ex = eng_.settings.exit;
        }
        SetText(coinHint_, Fmt(L"пусто — общий: %g%% / %g%%", en, ex));
    }

    // «Задать» — сохранить свои пороги монеты из полей (пустое поле — общий порог), «Общий» — убрать оба
    void SetCoinRule(bool set) {
        std::string base = NormCoin(GetText(coinName_));
        if (base.empty()) {
            SetText(status_, L"Впиши монету (например BP) или выбери позицию в таблице — пороги задаются для монеты.");
            SetLabelColor(status_, col::yellow);
            return;
        }
        double en = set ? GetNum(coinEntry_, NAN) : NAN, ex = set ? GetNum(coinExit_, NAN) : NAN;
        double effEn, effEx, maxEntry;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            if (!std::isnan(en)) eng_.coinEntry[base] = en;
            else eng_.coinEntry.erase(base);
            if (!std::isnan(ex)) eng_.coinExit[base] = ex;
            else eng_.coinExit.erase(base);
            effEn = std::isnan(en) ? eng_.settings.entry : en;
            effEx = std::isnan(ex) ? eng_.settings.exit : ex;
            maxEntry = eng_.settings.maxEntry;
        }
        std::wstring coin = W(base);
        bool own = !std::isnan(en) || !std::isnan(ex);
        std::wstring msg = own ? Fmt(L"%ls: вход от %.2f%%%ls, выход при %.2f%%%ls.", coin.c_str(), effEn,
                                     std::isnan(en) ? L" (общий)" : L" (свой)", effEx,
                                     std::isnan(ex) ? L" (общий)" : L" (свой)")
                               : Fmt(L"%ls: снова действуют общие пороги — вход от %.2f%%, выход при %.2f%%.",
                                     coin.c_str(), effEn, effEx);
        bool warn = false;
        if (effEx >= effEn) {
            msg += Fmt(L" Выход не ниже входа — новых входов по %ls не будет.", coin.c_str());
            warn = true;
        }
        if (effEn > maxEntry) {
            msg += Fmt(L" Вход выше верхней границы «до %g%%» — входов по %ls не будет.", maxEntry, coin.c_str());
            warn = true;
        }
        AppendLog(FmtTime(NowMs() / 1000.0) + L"  " + msg + L"\r\n");
        SetText(status_, msg);
        SetLabelColor(status_, warn ? col::yellow : col::muted);
        SaveCoinRules();
        ShowCoinRule(base);
        Refresh();
    }

    // в ini: coinEntry=BP:2;  coinExit=BP:0.5;RIVER:1
    static std::wstring MapToText(const std::unordered_map<std::string, double>& m) {
        std::wstring s;
        for (auto& kv : m) s += W(kv.first) + Fmt(L":%g;", kv.second);
        return s;
    }
    static void TextToMap(const std::wstring& s, std::unordered_map<std::string, double>& m) {
        m.clear();
        size_t pos = 0;
        while (pos < s.size()) {
            size_t end = s.find(L';', pos);
            if (end == std::wstring::npos) end = s.size();
            std::wstring item = s.substr(pos, end - pos);
            size_t c = item.find(L':');
            if (c != std::wstring::npos && c > 0) {
                std::wstring num = item.substr(c + 1);
                for (auto& ch : num)
                    if (ch == L',') ch = L'.';
                wchar_t* stop = nullptr;
                double v = wcstod(num.c_str(), &stop);
                if (stop != num.c_str()) m[U8(item.substr(0, c))] = v;
            }
            pos = end + 1;
        }
    }
    void SaveCoinRules() {
        std::wstring en, ex;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            en = MapToText(eng_.coinEntry);
            ex = MapToText(eng_.coinExit);
        }
        IniPut(L"arbsim", L"coinEntry", en);
        IniPut(L"arbsim", L"coinExit", ex);
    }
    void LoadCoinRules() {
        std::wstring en = IniGet(L"arbsim", L"coinEntry", L""), ex = IniGet(L"arbsim", L"coinExit", L"");
        std::lock_guard<std::mutex> lk(eng_.mx);
        TextToMap(en, eng_.coinEntry);
        TextToMap(ex, eng_.coinExit);
    }

    void Remark() {
        std::lock_guard<std::mutex> lk(eng_.mx);
        for (auto& p : eng_.positions)
            if (p.q.Ok()) Mark(p, p.q, eng_.settings.mode);
    }

    void AppendLog(const std::wstring& text) {
        int len = GetWindowTextLengthW(log_);
        if (len > 60000) {
            SetWindowTextW(log_, L"");
            len = 0;
        }
        SendMessageW(log_, EM_SETSEL, len, len);
        SendMessageW(log_, EM_REPLACESEL, FALSE, (LPARAM)text.c_str());
    }

    void SetView(int v) {
        view_ = v;
        SetButtonKind(vnow_, v == V_OPEN ? BTN_PRIMARY : BTN_NORMAL);
        SetButtonKind(vhist_, v == V_HIST ? BTN_PRIMARY : BTN_NORMAL);
        SetButtonKind(vrules_, v == V_RULES ? BTN_PRIMARY : BTN_NORMAL);
        ShowWindow(open_, v == V_OPEN ? SW_SHOW : SW_HIDE);
        ShowWindow(trades_, v == V_HIST ? SW_SHOW : SW_HIDE);
        ShowWindow(rules_, v == V_RULES ? SW_SHOW : SW_HIDE);
        ShowWindow(close_, v == V_OPEN ? SW_SHOW : SW_HIDE);
        ShowWindow(hclear_, v == V_HIST ? SW_SHOW : SW_HIDE);
        Refresh();
    }

    // таблицы, счётчики и итоги
    void Refresh() {
        double now = NowMs() / 1000.0;
        openModel_.rows.clear();
        tradeModel_.rows.clear();
        int nOpen, nTrades, mode;
        double exitLevel;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            nOpen = (int)eng_.positions.size();
            nTrades = (int)eng_.trades.size();
            mode = eng_.settings.mode;
            exitLevel = eng_.settings.exit;
            for (const auto& p : eng_.positions) {
                ListRow r;
                r.key = RowKey(p.key, p.openedAt);
                double pct = p.pnl / std::max(1e-9, p.margin) * 100.0;
                auto pctCell = [](double v) { return std::isnan(v) ? std::wstring(L"—") : Fmt(L"%.2f%%", v); };
                auto ce = eng_.coinExit.find(p.base);
                bool own = ce != eng_.coinExit.end();
                double thr = own ? ce->second : exitLevel;
                r.cells = {W(p.base),
                           PairText(p.buy, p.sell),
                           Fmt(L"%.2f%%", p.entrySpread),
                           pctCell(p.curSpread),
                           pctCell(p.closeSpread),
                           Fmt(L"%.2f%%", thr) + (own ? L"  свой" : L""),
                           Fmt(L"%+.2f", p.pnl),
                           Fmt(L"%+.2f%%", pct),
                           std::isnan(p.liqDist) ? std::wstring(L"—") : Fmt(L"%.1f%%", p.liqDist * 100.0),
                           FmtDuration(now - p.openedAt)};
                r.sort = {NAN, NAN, p.entrySpread, p.curSpread, p.closeSpread, thr, p.pnl, pct, p.liqDist,
                          now - p.openedAt};
                // спред, по которому считается прибыль, — яркий (зелёный, если уже дошёл до порога выхода), второй — серый
                int active = mode == M_CUR ? 3 : 4, other = mode == M_CUR ? 4 : 3;
                double av = mode == M_CUR ? p.curSpread : p.closeSpread;
                r.cellColor[active] = !std::isnan(av) && av <= thr ? col::green : col::text;
                r.cellColor[other] = col::muted;
                r.cellColor[5] = own ? col::accent : col::muted;  // свой порог монеты — синим
                r.cellColor[6] = r.cellColor[7] = p.pnl >= 0 ? col::green : col::red;
                r.cellColor[8] = std::isnan(p.liqDist) ? col::muted
                                  : p.liqDist < 0.05    ? col::red
                                  : p.liqDist < 0.15    ? col::yellow
                                                        : col::muted;
                openModel_.rows.push_back(std::move(r));
            }
            if (view_ == V_HIST)
                for (const auto& t : eng_.trades) {
                    ListRow r;
                    r.key = RowKey(t.key, t.openedAt);
                    double pct = t.pnl / std::max(1e-9, t.margin) * 100.0;
                    r.cells = {W(t.base),
                               PairText(t.buy, t.sell),
                               Lev(t.lev),
                               Fmt(L"%.2f%%", t.entrySpread),
                               Fmt(L"%.2f%%", t.exitSpread),
                               FmtTime(t.openedAt, true),
                               FmtDuration(t.closedAt - t.openedAt),
                               ReasonText(t.reason),
                               Fmt(L"%+.2f", t.pnl),
                               Fmt(L"%+.2f%%", pct)};
                    r.sort = {NAN, NAN, t.lev, t.entrySpread, t.exitSpread, t.openedAt, t.closedAt - t.openedAt, NAN,
                              t.pnl, pct};
                    r.cellColor[7] = t.reason == R_LIQ ? col::red : t.reason == R_CONVERGED ? col::text : col::muted;
                    r.cellColor[8] = r.cellColor[9] = t.pnl >= 0 ? col::green : col::red;
                    tradeModel_.rows.push_back(std::move(r));
                }
        }
        int nRules = RefreshRules();
        ListApply(open_);
        if (view_ == V_HIST) ListApply(trades_);
        SetText(vnow_, Fmt(L"Открытые · %d", nOpen));
        SetText(vhist_, Fmt(L"История сделок · %d", nTrades));
        SetText(vrules_, Fmt(L"Пороги монет · %d", nRules));
        SetText(hinfo_, view_ == V_HIST    ? L"Закрытые сделки. Нажми строку — график со входом и выходом."
                        : view_ == V_RULES ? L"Свои пороги монет. Нажми строку — изменить в полях слева внизу."
                        : mode == M_CUR    ? L"Прибыль — по «Спред сейчас». Нажми строку — расчёт и график."
                                           : L"Прибыль — по «Спред выхода». Нажми строку — расчёт и график.");
        UpdateSummary();
        UpdateChart();
    }

    // таблица «Пороги монет»: все монеты со своим входом или выходом; возвращает их количество
    int RefreshRules() {
        ruleModel_.rows.clear();
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            std::set<std::string> coins;
            for (auto& kv : eng_.coinEntry) coins.insert(kv.first);
            for (auto& kv : eng_.coinExit) coins.insert(kv.first);
            double gEn = eng_.settings.entry, gEx = eng_.settings.exit;
            for (const auto& base : coins) {
                auto a = eng_.coinEntry.find(base);
                auto b = eng_.coinExit.find(base);
                bool ownEn = a != eng_.coinEntry.end(), ownEx = b != eng_.coinExit.end();
                double en = ownEn ? a->second : gEn, ex = ownEx ? b->second : gEx;
                const Position* pos = nullptr;
                for (const auto& p : eng_.positions)
                    if (p.base == base) pos = &p;
                ListRow r;
                r.key = base;
                r.cells = {W(base),
                           Fmt(L"%.2f%%", en) + (ownEn ? L"  свой" : L"  общий"),
                           Fmt(L"%.2f%%", ex) + (ownEx ? L"  свой" : L"  общий"),
                           pos ? PairText(pos->buy, pos->sell) : std::wstring(L"нет — бот ждёт спред"),
                           pos && !std::isnan(pos->curSpread) ? Fmt(L"%.2f%%", pos->curSpread) : std::wstring(L"—"),
                           pos ? Fmt(L"%+.2f", pos->pnl) : std::wstring(L"—")};
                r.sort = {NAN, en, ex, NAN, pos ? pos->curSpread : NAN, pos ? pos->pnl : NAN};
                r.cellColor[1] = ownEn ? col::accent : col::muted;
                r.cellColor[2] = ownEx ? col::accent : col::muted;
                if (!pos) r.cellColor[3] = col::muted;
                if (pos) r.cellColor[5] = pos->pnl >= 0 ? col::green : col::red;
                if (ex >= en) r.cellColor[0] = col::yellow;  // выход не ниже входа — входов не будет
                ruleModel_.rows.push_back(std::move(r));
            }
        }
        if (view_ == V_RULES) ListApply(rules_);
        return (int)ruleModel_.rows.size();
    }

    void UpdateSummary() {
        int n = 0, wins = 0, liqs = 0, nOpen = 0, maxPos = 0;
        double total = 0, open = 0, fees = 0, margin = 0;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            for (const auto& t : eng_.trades) {
                ++n;
                if (t.pnl > 0) ++wins;
                if (t.reason == R_LIQ) ++liqs;
                total += t.pnl;
                fees += t.fees;
            }
            for (const auto& p : eng_.positions) {
                open += p.pnl;
                margin += p.margin;
                fees += p.fees;  // у открытых — комиссии входа и будущего выхода
            }
            nOpen = (int)eng_.positions.size();
            maxPos = eng_.settings.maxPos;
        }
        std::wstring s = Fmt(L"Всего %+.2f$  (закрытые %+.2f$, открытые %+.2f$)\r\n", total + open, total, open);
        s += Fmt(L"Сделок %d", n) + (liqs ? Fmt(L" (ликвид. %d)", liqs) : std::wstring()) +
             Fmt(L"  ·  в плюсе %d (%.0f%%)  ·  средняя %+.2f$\r\n", wins, n ? wins * 100.0 / n : 0.0,
                 n ? total / n : 0.0);
        s += Fmt(L"Открыто %d/%d  ·  маржа %.0f$  ·  комиссии %.2f$", nOpen, maxPos, margin, fees);
        SetText(sum_, s);
        SetLabelColor(sum_, total + open >= 0 ? RGB(110, 231, 183) : RGB(252, 165, 165));
    }

    // --- сохранение позиций и сделок (папка history)
    void SaveState(bool force = false) {
        lastSave_ = NowMs() / 1000.0;
        std::vector<std::string> tl, ol;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            if (!eng_.dirty && !force) return;
            eng_.dirty = false;
            char buf[512];
            for (const auto& t : eng_.trades) {
                snprintf(buf, sizeof buf,
                         "%.0f,%.0f,%s,%d,%s,%s,%.2f,%.10g,%.10g,%.10g,%.10g,%.10g,%.4f,%.4f,%.6f,%.6f,%d,%g,%.4f,%d",
                         t.openedAt, t.closedAt, t.base.c_str(), t.kind, LegCode(t.buy).c_str(), LegCode(t.sell).c_str(),
                         t.qty * t.entryBuy, t.qty, t.entryBuy, t.entrySell, t.exitBuy, t.exitSell, t.entrySpread,
                         t.exitSpread, t.fees, t.pnl, t.reason, t.lev, t.margin, t.mode);
                tl.push_back(buf);
            }
            for (const auto& p : eng_.positions) {
                snprintf(buf, sizeof buf, "%.0f,%s,%d,%s,%s,%.2f,%.10g,%.10g,%.10g,%.4f,%.4f,%g,%.4f", p.openedAt,
                         p.base.c_str(), p.kind, LegCode(p.buy).c_str(), LegCode(p.sell).c_str(), p.qty * p.entryBuy,
                         p.qty, p.entryBuy, p.entrySell, p.entrySpread, p.feePct, p.lev, p.margin);
                ol.push_back(buf);
            }
        }
        WriteCsvRows(HistoryFile(L"arb_sim_trades.csv"), kTradesHeader, tl);
        WriteCsvRows(HistoryFile(L"arb_sim_open.csv"), kOpenHeader, ol);
    }

    void LoadState() {
        std::vector<std::vector<std::string>> tr, op;
        ReadCsvRows(HistoryFile(L"arb_sim_trades.csv"), tr);
        ReadCsvRows(HistoryFile(L"arb_sim_open.csv"), op);
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.trades.clear();
        eng_.positions.clear();
        for (auto& c : tr) {
            if (c.size() < 17) continue;
            Trade t;
            t.openedAt = atof(c[0].c_str());
            t.closedAt = atof(c[1].c_str());
            t.base = c[2];
            t.kind = atoi(c[3].c_str());
            if (t.openedAt <= 0 || t.base.empty() || t.kind < 0 || t.kind >= K_COUNT || !ParseLeg(c[4], t.buy) ||
                !ParseLeg(c[5], t.sell))
                continue;
            double notional = atof(c[6].c_str());
            t.qty = atof(c[7].c_str());
            t.entryBuy = atof(c[8].c_str());
            t.entrySell = atof(c[9].c_str());
            t.exitBuy = atof(c[10].c_str());
            t.exitSell = atof(c[11].c_str());
            t.entrySpread = atof(c[12].c_str());
            t.exitSpread = atof(c[13].c_str());
            t.fees = atof(c[14].c_str());
            t.pnl = atof(c[15].c_str());
            t.reason = std::max(0, std::min(R_COUNT - 1, atoi(c[16].c_str())));
            // файлы прошлой версии: без плеча, маржа = полная стоимость обеих сторон, расчёт по спреду выхода
            t.lev = c.size() > 17 ? std::max(1.0, atof(c[17].c_str())) : 1;
            t.margin = c.size() > 18 ? atof(c[18].c_str()) : notional + t.qty * t.entrySell;
            t.mode = c.size() > 19 ? atoi(c[19].c_str()) : M_CLOSE;
            t.key = MakeKey(t.kind, t.buy, t.sell, t.base);
            eng_.AddTrade(t);
        }
        for (auto& c : op) {
            if (c.size() < 11) continue;
            Position p;
            p.openedAt = atof(c[0].c_str());
            p.base = c[1];
            p.kind = atoi(c[2].c_str());
            if (p.openedAt <= 0 || p.base.empty() || p.kind < 0 || p.kind >= K_COUNT || !ParseLeg(c[3], p.buy) ||
                !ParseLeg(c[4], p.sell))
                continue;
            p.qty = atof(c[6].c_str());
            p.entryBuy = atof(c[7].c_str());
            p.entrySell = atof(c[8].c_str());
            p.entrySpread = atof(c[9].c_str());
            p.feePct = atof(c[10].c_str());
            if (p.qty <= 0 || p.entryBuy <= 0 || p.entrySell <= 0) continue;
            p.lev = c.size() > 11 ? std::max(1.0, atof(c[11].c_str())) : 1;
            p.margin = c.size() > 12 ? atof(c[12].c_str())
                                     : p.qty * (p.entryBuy * (p.buy.spot ? 1 : 1 / p.lev) +
                                                p.entrySell * (p.sell.spot ? 1 : 1 / p.lev));
            p.key = MakeKey(p.kind, p.buy, p.sell, p.base);
            p.fees = Fees(p, p.entryBuy, p.entrySell);
            p.pnl = -p.fees;  // до первого обновления цен
            eng_.positions.push_back(p);
        }
        eng_.dirty = false;
    }

    // --- график выбранной позиции или сделки
    void RequestChart() {
        std::string key = ItemOfRow(selRow_), base;
        int kind;
        Leg buy, sell;
        if (!ParseKey(key, kind, buy, sell, base)) return;
        int tf = Tf();
        lastRequest_ = NowMs() / 1000.0;
        loader_.Start(hwnd, WM_APP_CANDLES, [key, base, buy, sell, tf](ChartLoad& r) {
            r.key = key;
            r.tf = tf;
            std::thread other([&] { FetchCandles(sell.ex, sell.spot, base, tf, 600, r.sell, r.errS); });
            FetchCandles(buy.ex, buy.spot, base, tf, 600, r.buy, r.errB);
            other.join();
        });
    }

    void UpdateChart() {
        PairChartData d;
        d.light = IsOn(light_);
        d.tfMin = Tf();
        d.bookMode = true;
        d.junctionLabels = false;
        d.liveLabel = L"сейчас ";
        d.viewKey = selRow_ + "|" + std::to_string(d.tfMin);
        std::string key = ItemOfRow(selRow_), base;
        double opened = 0;
        size_t at = selRow_.rfind('@');
        if (at != std::string::npos) opened = atof(selRow_.c_str() + at + 1);
        int kind;
        Leg buy, sell;
        std::wstring cs;
        if (!ParseKey(key, kind, buy, sell, base)) {
            d.message = view_ == V_HIST ? L"Выбери сделку — здесь появится график связки с отметками входа и выхода"
                                        : L"Выбери позицию — здесь появится график связки и расчёт прибыли";
            SetText(cstat_, cs);
            SetText(calc_, view_ == V_HIST ? L"Нажми сделку в таблице — здесь будет расчёт её прибыли по спреду."
                                           : L"Нажми позицию в таблице — здесь будет расчёт прибыли по текущему спреду.");
            SetLabelColor(calc_, col::muted);
            PairChartSet(chart_, d);
            return;
        }
        std::wstring calc;
        COLORREF calcColor = col::text;
        d.coin = W(base);
        d.buyLeg = LegName(buy);
        d.sellLeg = LegName(sell);
        d.buyWord = buy.spot ? L"КУПИТЬ" : L"ЛОНГ";
        d.sellWord = sell.spot ? L"ПРОДАТЬ" : L"ШОРТ";
        d.spreadTitle = BuyAction(buy) + L"  →  " + SellAction(sell);
        d.candleLeg = d.buyLeg;
        std::vector<BookPoint> book;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            auto lq = eng_.live.find(key);
            if (lq != eng_.live.end()) {
                d.buyPrice = lq->second.buyAsk;
                d.sellPrice = lq->second.sellBid;
                d.liveSpread = lq->second.spread;
            }
            auto bk = eng_.book.find(key);
            if (bk != eng_.book.end()) book.assign(bk->second.begin(), bk->second.end());
            int mode = eng_.settings.mode;
            bool found = false;
            for (const auto& p : eng_.positions)
                if (p.key == key && (long long)p.openedAt == (long long)opened) {
                    found = true;
                    d.marks.push_back({p.openedAt, Fmt(L"вход %.2f%%", p.entrySpread), RGB(22, 163, 74)});
                    // порог выхода этой позиции (свой для монеты или общий) — пунктиром
                    auto ce = eng_.coinExit.find(p.base);
                    bool own = ce != eng_.coinExit.end();
                    double thr = own ? ce->second : eng_.settings.exit;
                    d.levels.push_back({thr, Fmt(own ? L"выход %.2f%% (свой)" : L"выход %.2f%%", thr),
                                        RGB(234, 179, 8)});
                    // расчёт прибыли по спреду: вход → сейчас, доход от схождения, комиссии, итог на маржу
                    double sp = mode == M_CUR ? p.curSpread : p.closeSpread;
                    double notional = p.qty * p.entryBuy, pct = p.pnl / std::max(1e-9, p.margin) * 100.0;
                    calc = W(p.base) + L"  ·  " + PairText(p.buy, p.sell) + L"  ·  " + Lev(p.lev) + L"\r\n";
                    if (std::isnan(sp)) {
                        calc += L"Ждём цены с бирж…";
                        d.note = L"ждём цены с бирж…";
                    } else {
                        calc += Fmt(L"Спред %.2f%% → %.2f%% (%ls) = %+.2f%%\r\n", p.entrySpread, sp,
                                    mode == M_CUR ? L"сейчас" : L"выход", p.entrySpread - sp);
                        calc += Fmt(L"× объём %.2f$ ≈ %+.2f$  ·  комиссии −%.2f$\r\n", notional, p.gross, p.fees);
                        calc += Fmt(L"Итог %+.2f$ = %+.2f%% на маржу %.2f$\r\n", p.pnl, pct, p.margin);
                        int leg = 0;
                        double ld = LiqDist(p, p.q, &leg);
                        if (p.lev <= 1)
                            calc += L"Плечо 1x — ликвидация практически невозможна";
                        else if (!std::isnan(ld))
                            calc += Fmt(L"До ликвидации %ls %.1f%% (цена %ls)", leg == 0 ? L"лонга" : L"шорта",
                                        ld * 100.0, FmtPrice(leg == 0 ? LongLiq(p) : ShortLiq(p)).c_str());
                        calcColor = p.pnl >= 0 ? RGB(110, 231, 183) : RGB(252, 165, 165);
                        d.note = Fmt(L"итог %+.2f$ (%+.1f%% на маржу)", p.pnl, pct);
                    }
                }
            if (!found)
                for (const auto& t : eng_.trades)
                    if (t.key == key && (long long)t.openedAt == (long long)opened) {
                        found = true;
                        d.marks.push_back({t.openedAt, Fmt(L"вход %.2f%%", t.entrySpread), RGB(22, 163, 74)});
                        d.marks.push_back({t.closedAt, Fmt(L"выход %.2f%%", t.exitSpread), RGB(220, 38, 38)});
                        double pct = t.pnl / std::max(1e-9, t.margin) * 100.0, gross = t.pnl + t.fees;
                        calc = W(t.base) + L"  ·  " + PairText(t.buy, t.sell) + L"  ·  " + Lev(t.lev) + L"  ·  " +
                               ReasonText(t.reason) + L"\r\n";
                        if (t.reason == R_LIQ) {
                            calc += L"Одна сторона потеряла всю маржу, вторую закрыли по рынку\r\n";
                            calc += Fmt(L"Результат сторон ≈ %+.2f$  ·  комиссии −%.2f$\r\n", gross, t.fees);
                        } else {
                            calc += Fmt(L"Спред %.2f%% → %.2f%% (%ls) = %+.2f%%\r\n", t.entrySpread, t.exitSpread,
                                        t.mode == M_CUR ? L"по текущему" : L"по выходу", t.entrySpread - t.exitSpread);
                            calc += Fmt(L"× объём %.2f$ ≈ %+.2f$  ·  комиссии −%.2f$\r\n", t.qty * t.entryBuy, gross,
                                        t.fees);
                        }
                        calc += Fmt(L"Итог %+.2f$ = %+.2f%% на маржу %.2f$\r\n", t.pnl, pct, t.margin);
                        calc += L"Открыта " + FmtTime(t.openedAt, true) + L", длилась " +
                                FmtDuration(t.closedAt - t.openedAt);
                        calcColor = t.pnl >= 0 ? RGB(110, 231, 183) : RGB(252, 165, 165);
                        d.note = Fmt(L"итог %+.2f$ (%+.1f%% на маржу)  ·  %ls", t.pnl, pct, ReasonText(t.reason));
                    }
            if (!found) calc = L"Эта сделка больше не найдена (её удалили или очистили историю).";
            if (!eng_.Running()) d.note += L"   симуляция остановлена";
        }
        if (shown_.key != key || shown_.tf != d.tfMin) {
            d.message = L"Загружаю свечи с бирж…";
            cs = L"загрузка…";
        } else if (shown_.buy.empty()) {
            d.message = L"Не удалось загрузить свечи " + d.buyLeg + L": " + W(shown_.errB);
        } else {
            d.candles = shown_.buy;
            std::unordered_map<long long, double> ps;
            for (auto& c : shown_.sell) ps[std::llround(c.t)] = c.c;
            d.spread.assign(d.candles.size(), NAN);
            d.spreadBook.assign(d.candles.size(), 0);
            for (size_t i = 0; i < d.candles.size(); ++i) {
                auto it = ps.find(std::llround(d.candles[i].t));
                if (it != ps.end() && d.candles[i].c > 0)
                    d.spread[i] = (it->second - d.candles[i].c) / d.candles[i].c * 100.0;
            }
            // пока бот следит за связкой, спред записывается по стакану — им и рисуем эту часть
            if (!book.empty()) {
                long long span = 60LL * d.tfMin;
                std::unordered_map<long long, double> byBucket;
                for (auto& p : book) byBucket[p.minute / span] = p.spread;
                for (size_t i = 0; i < d.candles.size(); ++i) {
                    auto it = byBucket.find(std::llround(d.candles[i].t) / span);
                    if (it == byBucket.end()) continue;
                    d.spread[i] = it->second;
                    d.spreadBook[i] = 1;
                }
            }
            cs = Fmt(L"свечей: %d  ·  обновлено в %ls", (int)d.candles.size(), FmtTime(loadedAt_).c_str());
            if (loader_.busy) cs += L"  ·  обновляю…";
        }
        SetText(cstat_, cs);
        SetText(calc_, calc);
        SetLabelColor(calc_, calcColor);
        PairChartSet(chart_, d);
    }
};

}  // namespace

Page* CreateArbSimPage() { return new ArbSimPage(); }
