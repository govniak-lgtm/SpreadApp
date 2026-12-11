// Раздел «Торговля по API»: автоматически повторяет логику «Симуляции арбитража», но может
// отправлять реальные рыночные ордера на биржи. По умолчанию — бумажный режим.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "api_keys.h"
#include "api_trade.h"
#include "arb_common.h"
#include "history.h"
#include "net.h"
#include "pages.h"
#include "pairchart.h"
#include "ui.h"

namespace {

enum { M_CUR = 0, M_CLOSE = 1 };

struct Settings {
    bool ex[EX_COUNT] = {};
    bool kind[K_COUNT] = {true, true, true, false};
    double entry = 1, maxEntry = 20, exit = 0.2, minVol = 50000, capital = 100, fee = 0.1;
    double maxOrder = 20, maxHoldH = 24;
    int hold = 6, maxPos = 5, interval = 3, mode = M_CUR;
    bool real = false;
};

struct Quotes {
    double buyBid = 0, buyAsk = 0, sellBid = 0, sellAsk = 0;
    bool Ok() const { return buyBid > 0 && buyAsk > 0 && sellBid > 0 && sellAsk > 0; }
    double Cur() const { return (sellBid - buyAsk) / buyAsk * 100.0; }
    double Close() const { return (sellAsk - buyBid) / buyBid * 100.0; }
};

void ExitPrices(const Quotes& q, int mode, double& xb, double& xs) {
    if (mode == M_CUR) {
        xb = q.buyAsk;
        xs = q.sellBid;
    } else {
        xb = q.buyBid;
        xs = q.sellAsk;
    }
}

struct Cand {
    std::string key, base;
    int kind = 0;
    Leg buy, sell;
    Quotes q;
    double spread = 0, vol = 0;
};

struct Position {
    std::string key, base;
    int kind = 0;
    Leg buy, sell;
    double openedAt = 0, qty = 0, entryBuy = 0, entrySell = 0, entrySpread = 0, margin = 0;
    double curSpread = NAN, closeSpread = NAN, pnl = 0, fees = 0, feePct = 0.1;
    Quotes q;  // последние цены — нужны для бумажного закрытия
    bool real = false, closing = false, retryClose = false;
    bool buyClosed = false, sellClosed = false;  // закрытие реальной позиции идёт по ногам
    double exitBuy = 0, exitSell = 0;
    std::string state = "открыта";
    std::string buyId, sellId;
};

struct Trade {
    std::string key, base;
    int kind = 0;
    Leg buy, sell;
    double openedAt = 0, closedAt = 0, qty = 0, entryBuy = 0, entrySell = 0, exitBuy = 0, exitSell = 0;
    double entrySpread = 0, exitSpread = 0, fees = 0, pnl = 0;
    int reason = 0;
    bool real = false;
};

struct OrderLog {
    double t = 0;
    int ex = 0;
    std::string what, side, result;
    bool ok = false;
};

struct Action {
    bool open = false;
    Cand c;
    Position p;
    int reason = 0;
    double qty = 0;
};

const wchar_t* ReasonText(int r) {
    switch (r) {
        case 0: return L"спред сошёлся";
        case 1: return L"вышло время";
        case 2: return L"закрыта вручную";
        case 3: return L"закрыть всё";
        default: return L"ошибка";
    }
}

const double kPauseSec = 300;

std::wstring PairText(Leg b, Leg s) { return LegName(b) + L" → " + LegName(s); }

// Точка спреда по стакану, записанная раз в минуту (как в «Арбитраже»)
struct BookPoint {
    long long minute = 0;
    double spread = 0;
};
struct LiveQ {
    double buyAsk = 0, sellBid = 0;
    double spread = NAN;
};

class Engine {
public:
    std::mutex mx;
    Settings settings;
    std::vector<Position> pos;
    std::vector<Trade> trades;
    std::vector<OrderLog> orders;
    std::wstring status, errors;
    std::vector<std::wstring> newLog;
    std::set<std::string> closeReq;
    bool closeAll = false;
    bool warnKeys = false;
    std::string watchKey;  // связка, выбранная в таблице: её спред пишется для графика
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
    void AddTrade(const Trade& t) {
        trades.push_back(t);
        while (trades.size() > 3000) trades.erase(trades.begin());
    }

private:
    std::atomic<bool> running_{false};
    std::atomic<int> gen_{0};
    HWND notify_ = nullptr;
    std::unordered_map<std::string, double> since_;
    std::unordered_map<std::string, double> pause_;

    void Log(const std::wstring& s) { newLog.push_back(FmtTime(NowMs() / 1000.0) + L"  " + s); }

    void Loop(int gen) {
        while (gen_ == gen) {
            Cycle(gen);
            int interval;
            {
                std::lock_guard<std::mutex> lk(mx);
                interval = std::max(2, settings.interval);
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

    static void Mark(Position& p, const Quotes& q, int mode) {
        p.q = q;
        p.curSpread = q.Cur();
        p.closeSpread = q.Close();
        double xb, xs;
        ExitPrices(q, mode, xb, xs);
        double gross = p.qty * (xb - p.entryBuy) + p.qty * (p.entrySell - xs);
        p.fees = p.feePct / 100.0 * p.qty * (p.entryBuy + p.entrySell + xb + xs);
        p.pnl = gross - p.fees;
    }

    void Cycle(int gen);
    void DoOpen(const Action& a, const Settings& s);
    void DoClose(const Action& a, const Settings& s);

    void AddOrder(int ex, const std::string& what, const wchar_t* side, const ApiOrderResult& r) {
        OrderLog l;
        l.t = NowMs() / 1000.0;
        l.ex = ex;
        l.what = what;
        l.side = U8(side);
        l.ok = r.ok;
        l.result = r.ok ? (r.id.empty() ? "OK" : r.id) : r.err;
        orders.push_back(l);
        while (orders.size() > 500) orders.erase(orders.begin());
    }
};

// ---------------------------------------------------------------- движок
void Engine::Cycle(int gen) {
    Settings s;
    {
        std::lock_guard<std::mutex> lk(mx);
        s = settings;
    }
    bool need[EX_COUNT] = {};
    bool any = false;
    for (int e = 0; e < EX_COUNT; ++e) {
        need[e] = s.ex[e];
        any = any || s.ex[e];
    }
    if (!any) {
        {
            std::lock_guard<std::mutex> lk(mx);
            status = L"Не выбрана ни одна биржа.";
        }
        PostMessageW(notify_, WM_APP_API, 0, 0);
        return;
    }
    Snapshot snap;
    FetchSnapshot(need, true, true, snap);
    if (gen_ != gen) return;
    const double now = NowMs() / 1000.0;

    std::vector<Cand> cands;
    ForEachPair(snap, need, s.kind, [&](int kind, Leg b, Leg sl, const std::string& base) {
        Quotes q;
        if (!GetQuotes(snap, b, sl, base, q)) return;
        const Quote* qb = snap.Find(b, base);
        const Quote* qs = snap.Find(sl, base);
        if (!qb || !qs) return;
        double sp = q.Cur();
        if (sp < s.entry || sp > s.maxEntry) return;
        double vol = std::min(qb->vol, qs->vol);
        if (vol < s.minVol) return;
        cands.push_back({MakeKey(kind, b, sl, base), base, kind, b, sl, q, sp, vol});
    });
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.spread > b.spread; });

    std::unordered_map<std::string, double> since;
    for (auto& c : cands) {
        auto it = since_.find(c.key);
        since[c.key] = it != since_.end() ? it->second : now;
    }
    since_.swap(since);

    std::vector<Action> actions;
    bool keysOk[EX_COUNT] = {};
    if (s.real)
        for (int e = 0; e < EX_COUNT; ++e)
            if (s.ex[e]) keysOk[e] = ApiHasKeys(e);
    {
        std::lock_guard<std::mutex> lk(mx);
        for (auto& p : pos) {
            Quotes q;
            if (GetQuotes(snap, p.buy, p.sell, p.base, q)) Mark(p, q, s.mode);
        }
        // выходы
        for (auto& p : pos) {
            if (p.closing) continue;
            int reason = -1;
            if (closeAll) reason = 3;
            else if (closeReq.count(p.key) || p.retryClose) reason = 2;
            else {
                double ex = s.mode == M_CUR ? p.curSpread : p.closeSpread;
                if (!std::isnan(ex) && ex <= s.exit) reason = 0;
            }
            if (reason < 0 && s.maxHoldH > 0 && now - p.openedAt >= s.maxHoldH * 3600) reason = 1;
            if (reason < 0) continue;
            p.closing = true;
            Action a;
            a.open = false;
            a.p = p;
            a.reason = reason;
            actions.push_back(a);
        }
        closeAll = false;
        closeReq.clear();
        for (auto it = pause_.begin(); it != pause_.end();) it = it->second < now ? pause_.erase(it) : std::next(it);

        // входы
        int slots = s.maxPos - (int)pos.size();
        std::set<std::string> coins;
        for (auto& p : pos) coins.insert(p.base);
        for (auto& c : cands) {
            if (slots <= 0) break;
            if (now - since_[c.key] < s.hold) continue;
            if (pause_.count(c.key)) continue;
            if (coins.count(c.base)) continue;
            if (s.real && (!keysOk[c.buy.ex] || !keysOk[c.sell.ex])) {
                warnKeys = true;
                continue;
            }
            double qty = s.capital / (c.q.buyAsk + c.q.sellBid);
            if (s.maxOrder > 0) qty = std::min(qty, s.maxOrder / c.q.buyAsk);
            if (s.maxOrder > 0) qty = std::min(qty, s.maxOrder / c.q.sellBid);
            if (!(qty > 0)) continue;
            Action a;
            a.open = true;
            a.c = c;
            a.qty = qty;
            actions.push_back(a);
            coins.insert(c.base);
            slots--;
        }

        // 3. живые цены и запись спреда по стакану (раз в минуту) для позиций и выбранной связки
        std::set<std::string> track;
        for (auto& p : pos) track.insert(p.key);
        if (!watchKey.empty()) track.insert(watchKey);
        long long minute = (long long)std::floor(now / 60.0) * 60;
        for (auto& key : track) {
            int k;
            Leg b, sl;
            std::string base;
            if (!ParseKey(key, k, b, sl, base)) continue;
            Quotes q;
            if (!GetQuotes(snap, b, sl, base, q)) continue;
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
        for (auto it = live.begin(); it != live.end();) it = track.count(it->first) ? std::next(it) : live.erase(it);
        for (auto it = book.begin(); it != book.end();) {
            bool stale = !track.count(it->first) && (it->second.empty() || it->second.back().minute < now - 86400);
            it = stale ? book.erase(it) : std::next(it);
        }

        errors = snap.Errors();
        double openPnl = 0;
        for (auto& p : pos) openPnl += p.pnl;
        status = Fmt(L"Обновлено в %ls  ·  связок: %d  ·  позиций: %d/%d  ·  в открытых %+.2f$  ·  %ls",
                     FmtTime(now).c_str(), (int)cands.size(), (int)pos.size(), s.maxPos, openPnl,
                     s.real ? L"РЕАЛЬНЫЕ ОРДЕРА" : L"бумажный режим");
        if (s.real) status += warnKeys ? L"  ·  нет ключей для некоторых бирж" : L"";
    }

    for (auto& a : actions) {
        if (gen_ != gen) return;
        if (a.open) DoOpen(a, s);
        else DoClose(a, s);
    }
    if (gen_ != gen) return;
    PostMessageW(notify_, WM_APP_API, 0, 0);
}

void Engine::DoOpen(const Action& a, const Settings& s) {
    Position p;
    p.key = a.c.key;
    p.base = a.c.base;
    p.kind = a.c.kind;
    p.buy = a.c.buy;
    p.sell = a.c.sell;
    p.openedAt = NowMs() / 1000.0;
    p.qty = a.qty;
    p.entrySpread = a.c.spread;
    p.feePct = s.fee;
    p.real = s.real;
    p.margin = a.qty * (a.c.q.buyAsk + a.c.q.sellBid);

    if (!s.real) {
        p.entryBuy = a.c.q.buyAsk;
        p.entrySell = a.c.q.sellBid;
        Mark(p, a.c.q, s.mode);
        std::lock_guard<std::mutex> lk(mx);
        pos.push_back(p);
        Log(Fmt(L"ВХОД (бумага) %ls: %ls по %ls + %ls по %ls, спред %.2f%%, %.2f$.",
                W(p.base).c_str(), BuyAction(p.buy).c_str(), FmtPrice(p.entryBuy).c_str(), SellAction(p.sell).c_str(),
                FmtPrice(p.entrySell).c_str(), p.entrySpread, p.qty * p.entryBuy));
        return;
    }

    ApiOrder ob{p.buy.ex, p.buy.spot, p.base, p.qty, true, false, a.c.q.buyAsk};
    ApiOrder os{p.sell.ex, p.sell.spot, p.base, p.qty, false, false, a.c.q.sellBid};
    ApiOrderResult rb = ApiMarketOrder(ob);
    ApiOrderResult rs = ApiMarketOrder(os);
    {
        std::lock_guard<std::mutex> lk(mx);
        AddOrder(p.buy.ex, ApiInstrument(p.buy.ex, p.buy.spot, p.base), L"купить", rb);
        AddOrder(p.sell.ex, ApiInstrument(p.sell.ex, p.sell.spot, p.base), L"продать", rs);
    }

    if (rb.ok && rs.ok) {
        double qb = rb.filledQty > 0 ? rb.filledQty : p.qty;
        double qs = rs.filledQty > 0 ? rs.filledQty : p.qty;
        p.qty = std::min(qb, qs);  // закрывать будем только то, что точно есть с обеих сторон
        p.margin = p.qty * (a.c.q.buyAsk + a.c.q.sellBid);
        p.entryBuy = rb.avgPrice > 0 ? rb.avgPrice : a.c.q.buyAsk;
        p.entrySell = rs.avgPrice > 0 ? rs.avgPrice : a.c.q.sellBid;
        p.buyId = rb.id;
        p.sellId = rs.id;
        Mark(p, a.c.q, s.mode);
        bool uneven = std::fabs(qb - qs) > 1e-12;
        std::lock_guard<std::mutex> lk(mx);
        pos.push_back(p);
        Log(Fmt(L"ВХОД %ls: %ls по %ls + %ls по %ls, спред %.2f%%, объём %.2f$.",
                W(p.base).c_str(), BuyAction(p.buy).c_str(), FmtPrice(p.entryBuy).c_str(), SellAction(p.sell).c_str(),
                FmtPrice(p.entrySell).c_str(), p.entrySpread, p.qty * p.entryBuy));
        if (uneven)
            Log(Fmt(L"ВНИМАНИЕ %ls: ноги исполнились на разное количество (%.8g и %.8g) — проверь биржу.",
                    W(p.base).c_str(), qb, qs));
        return;
    }

    if (rb.ok || rs.ok) {
        // исполнилась только одна нога — сразу закрываем её, чтобы не остаться с открытой позицией
        bool buyFilled = rb.ok;
        Position one = p;
        one.qty = buyFilled ? (rb.filledQty > 0 ? rb.filledQty : p.qty) : (rs.filledQty > 0 ? rs.filledQty : p.qty);
        ApiOrder fix;
        fix.ex = buyFilled ? p.buy.ex : p.sell.ex;
        fix.spot = buyFilled ? p.buy.spot : p.sell.spot;
        fix.base = p.base;
        fix.qty = one.qty;
        fix.buy = !buyFilled;
        fix.close = true;
        fix.price = buyFilled ? a.c.q.buyBid : a.c.q.sellAsk;
        ApiOrderResult rf = ApiMarketOrder(fix);
        std::lock_guard<std::mutex> lk(mx);
        AddOrder(fix.ex, ApiInstrument(fix.ex, fix.spot, fix.base), L"закрыть одну ногу", rf);
        pause_[p.key] = NowMs() / 1000.0 + kPauseSec;
        Log(Fmt(L"ВНИМАНИЕ %ls: сработала только одна нога, вторая закрыта обратной сделкой (%ls). Проверь биржу.",
                W(p.base).c_str(), rf.ok ? L"успешно" : L"не удалось — закрой вручную"));
        return;
    }

    std::lock_guard<std::mutex> lk(mx);
    pause_[p.key] = NowMs() / 1000.0 + kPauseSec;
    Log(Fmt(L"ВХОД НЕ СОСТОЯЛСЯ %ls: %ls / %ls", W(p.base).c_str(), W(rb.err).c_str(), W(rs.err).c_str()));
}

void Engine::DoClose(const Action& a, const Settings& s) {
    Position p = a.p;
    const double now = NowMs() / 1000.0;
    bool buyClosed = p.buyClosed, sellClosed = p.sellClosed;
    double xb = p.exitBuy, xs = p.exitSell;
    std::wstring err;

    if (!p.real) {
        if (p.q.Ok()) ExitPrices(p.q, s.mode, xb, xs);
        else {
            xb = p.entryBuy;
            xs = p.entrySell;
        }
        buyClosed = sellClosed = true;
    } else {
        // закрываем только те ноги, которые ещё не закрыты: иначе при сбое второй ноги
        // первая закрылась бы повторно и открыла противоположную позицию
        if (!buyClosed) {
            ApiOrder ob{p.buy.ex, p.buy.spot, p.base, p.qty, false, true, p.q.Ok() ? p.q.buyBid : p.entryBuy};
            ApiOrderResult rb = ApiMarketOrder(ob);
            {
                std::lock_guard<std::mutex> lk(mx);
                AddOrder(p.buy.ex, ApiInstrument(p.buy.ex, p.buy.spot, p.base), L"закрыть лонг", rb);
            }
            if (rb.ok) {
                buyClosed = true;
                xb = rb.avgPrice > 0 ? rb.avgPrice : (p.q.Ok() ? p.q.buyBid : p.entryBuy);
            } else {
                err += W(rb.err);
            }
        }
        if (!sellClosed) {
            ApiOrder os{p.sell.ex, p.sell.spot, p.base, p.qty, true, true, p.q.Ok() ? p.q.sellAsk : p.entrySell};
            ApiOrderResult rs = ApiMarketOrder(os);
            {
                std::lock_guard<std::mutex> lk(mx);
                AddOrder(p.sell.ex, ApiInstrument(p.sell.ex, p.sell.spot, p.base), L"закрыть шорт", rs);
            }
            if (rs.ok) {
                sellClosed = true;
                xs = rs.avgPrice > 0 ? rs.avgPrice : (p.q.Ok() ? p.q.sellAsk : p.entrySell);
            } else {
                if (!err.empty()) err += L" / ";
                err += W(rs.err);
            }
        }
    }

    std::lock_guard<std::mutex> lk(mx);
    auto it = pos.begin();
    for (; it != pos.end(); ++it)
        if (it->key == p.key) break;
    if (it == pos.end()) return;  // позицию уже убрали
    if (buyClosed) {
        it->buyClosed = true;
        it->exitBuy = xb;
    }
    if (sellClosed) {
        it->sellClosed = true;
        it->exitSell = xs;
    }
    if (!(buyClosed && sellClosed)) {
        it->closing = false;
        it->retryClose = true;
        it->state = "закрыта одна нога";
        Log(Fmt(L"ЗАКРЫТИЕ НЕ УДАЛОСЬ %ls: %ls. Повторю в следующем цикле.", W(p.base).c_str(), err.c_str()));
        return;
    }

    Trade t;
    t.key = it->key;
    t.base = it->base;
    t.kind = it->kind;
    t.buy = it->buy;
    t.sell = it->sell;
    t.openedAt = it->openedAt;
    t.closedAt = now;
    t.qty = it->qty;
    t.entryBuy = it->entryBuy;
    t.entrySell = it->entrySell;
    t.exitBuy = it->exitBuy > 0 ? it->exitBuy : xb;
    t.exitSell = it->exitSell > 0 ? it->exitSell : xs;
    t.entrySpread = it->entrySpread;
    t.exitSpread = s.mode == M_CUR ? it->curSpread : it->closeSpread;
    if (std::isnan(t.exitSpread)) t.exitSpread = it->entrySpread;
    t.reason = a.reason;
    t.real = it->real;
    double gross = it->qty * (t.exitBuy - it->entryBuy) + it->qty * (it->entrySell - t.exitSell);
    t.fees = it->feePct / 100.0 * it->qty * (it->entryBuy + it->entrySell + t.exitBuy + t.exitSell);
    t.pnl = gross - t.fees;
    double openedAt = it->openedAt;

    pos.erase(it);
    AddTrade(t);
    pause_[p.key] = now + kPauseSec;
    Log(Fmt(L"%ls %ls (%ls): %.2f%% → %.2f%%. Итог %+.2f$ за %ls.", p.real ? L"ЗАКРЫТО" : L"ЗАКРЫТО (бумага)",
            W(p.base).c_str(), ReasonText(a.reason), t.entrySpread, t.exitSpread, t.pnl,
            FmtDuration(now - openedAt).c_str()));
}

// ---------------------------------------------------------------- интерфейс
enum {
    ID_START = 600,
    ID_CLOSEALL,
    ID_RESET,
    ID_EX0 = 610,
    ID_ENTRY = 620,
    ID_MAXENTRY,
    ID_HOLD,
    ID_EXIT,
    ID_MAXHOLD,
    ID_VOL,
    ID_CAPITAL,
    ID_MAXORDER,
    ID_MAXPOS,
    ID_FEE,
    ID_INT,
    ID_MODE = 640,
    ID_REAL,
    ID_VPOS = 645,
    ID_VTRADES,
    ID_VORDERS,
    ID_PLIST = 650,
    ID_TLIST,
    ID_ORDERS,
    ID_KEYEX = 660,
    ID_KEY,
    ID_SECRET,
    ID_PASS,
    ID_SAVEKEY,
    ID_CHECKKEY,
    ID_DELKEY,
    ID_LOG = 670,
    ID_STATUS,
    ID_CHART = 672,
    ID_TF,
    ID_LIGHT,
    ID_CSTAT,
};
const int kEx[6] = {EX_BINGX, EX_GATE, EX_BYBIT, EX_BINANCE, EX_OKX, EX_MEXC};
static_assert(ID_EX0 + 5 < ID_ENTRY, "номера галочек бирж налезают на поля");

const char* kTradesHeader =
    "opened,closed,coin,kind,buy,sell,qty,entry_buy,entry_sell,exit_buy,exit_sell,entry_spread_pct,exit_spread_pct,"
    "fees_usd,pnl_usd,reason,real";
const char* kOpenHeader =
    "opened,coin,kind,buy,sell,qty,entry_buy,entry_sell,entry_spread_pct,fee_pct,real,status";

class ApiPage : public Page {
public:
    const wchar_t* Name() override { return L"Торговля по API"; }

    void Create() override {
        title_ = MakeLabel(hwnd, L"Торговля по API", col::text, g_fontTitle);
        hint_ = MakeLabel(hwnd,
                          L"Тот же отбор связок, что в «Симуляции», только ордера уходят на биржу. По умолчанию "
                          L"включён бумажный режим: сделки считаются, но никуда не отправляются. Реальный режим "
                          L"включается галочкой и подтверждением; плечо не используется — на каждую ногу идёт "
                          L"половина суммы. Нажми строку в таблице — под ней появится график связки.",
                          col::muted, g_font, 0, true);
        start_ = MakeButton(hwnd, ID_START, L"▶  Запустить", BTN_PRIMARY);
        closeAll_ = MakeButton(hwnd, ID_CLOSEALL, L"Закрыть всё", BTN_DANGER);
        reset_ = MakeButton(hwnd, ID_RESET, L"Сбросить", BTN_NORMAL);

        lblEx_ = MakeLabel(hwnd, L"Биржи:", col::muted);
        for (int i = 0; i < 6; ++i) ex_[i] = MakeToggle(hwnd, ID_EX0 + i, ExName(kEx[i]), true);

        struct F { const wchar_t* before; const wchar_t* def; int w; const wchar_t* after; bool row; };
        const F fs[] = {
            {L"Входить при спреде от", L"1", 56, L"% до", false},
            {L"", L"20", 56, L"%", false},
            {L"держится от", L"6", 48, L"сек", false},
            {L"выходить при", L"0.2", 56, L"%", false},
            {L"держать не дольше", L"24", 48, L"ч", false},
            {L"объём 24ч от $", L"50000", 90, nullptr, true},
            {L"своих денег на связку $", L"100", 70, nullptr, false},
            {L"макс. сумма одной ноги $", L"20", 70, nullptr, false},
            {L"макс. позиций", L"5", 44, nullptr, false},
            {L"комиссия, %", L"0.1", 56, nullptr, false},
            {L"обновлять каждые", L"3", 44, L"сек", false},
        };
        static const int ids[] = {ID_ENTRY, ID_MAXENTRY, ID_HOLD, ID_EXIT, ID_MAXHOLD,
                                  ID_VOL,   ID_CAPITAL,  ID_MAXORDER, ID_MAXPOS, ID_FEE, ID_INT};
        for (int i = 0; i < 11; ++i) {
            before_[i] = fs[i].before[0] ? MakeLabel(hwnd, fs[i].before, col::muted) : nullptr;
            edit_[i] = MakeEdit(hwnd, ids[i], fs[i].def);
            after_[i] = fs[i].after ? MakeLabel(hwnd, fs[i].after, col::muted) : nullptr;
            newRow_[i] = fs[i].row;
            width_[i] = fs[i].w;
        }

        lblMode_ = MakeLabel(hwnd, L"считать по", col::muted);
        mode_ = MakeCombo(hwnd, ID_MODE);
        SendMessageW(mode_, CB_ADDSTRING, 0, (LPARAM)L"текущему спреду");
        SendMessageW(mode_, CB_ADDSTRING, 0, (LPARAM)L"спреду выхода");
        SendMessageW(mode_, CB_SETCURSEL, 0, 0);
        real_ = MakeToggle(hwnd, ID_REAL, L"РЕАЛЬНЫЕ ОРДЕРА", false);
        realWarn_ = MakeLabel(hwnd, L"", col::red);

        vpos_ = MakeButton(hwnd, ID_VPOS, L"Позиции", BTN_PRIMARY);
        vtrades_ = MakeButton(hwnd, ID_VTRADES, L"Сделки", BTN_NORMAL);
        vorders_ = MakeButton(hwnd, ID_VORDERS, L"Ордера", BTN_NORMAL);

        pos_ = MakeList(hwnd, ID_PLIST,
                        {{L"Монета", 76, false},
                         {L"Связка", 190, false},
                         {L"Вход", 84, true},
                         {L"Сейчас", 84, true},
                         {L"Выход", 84, true},
                         {L"Прибыль, $", 96, true},
                         {L"На маржу", 90, true},
                         {L"Режим", 80, false},
                         {L"Статус", 130, false},
                         {L"В сделке", 100, true}},
                        &posModel_);
        trades_ = MakeList(hwnd, ID_TLIST,
                           {{L"Монета", 76, false},
                            {L"Связка", 190, false},
                            {L"Вход", 84, true},
                            {L"Выход", 84, true},
                            {L"Открыта", 104, true},
                            {L"Длилась", 96, true},
                            {L"Комиссии, $", 96, true},
                            {L"Итог, $", 96, true},
                            {L"Причина", 130, false},
                            {L"Режим", 80, false}},
                           &tradeModel_);
        ShowWindow(trades_, SW_HIDE);
        orders_ = MakeList(hwnd, ID_ORDERS,
                           {{L"Время", 100, true},
                            {L"Биржа", 90, false},
                            {L"Инструмент", 190, false},
                            {L"Действие", 150, false},
                            {L"Результат", 320, false}},
                           &orderModel_);
        ShowWindow(orders_, SW_HIDE);

        lblChart_ = MakeLabel(hwnd, L"График:", col::muted);
        tf_ = MakeCombo(hwnd, ID_TF);
        for (const wchar_t* s : {L"1 минута", L"5 минут", L"15 минут", L"1 час"})
            SendMessageW(tf_, CB_ADDSTRING, 0, (LPARAM)s);
        SendMessageW(tf_, CB_SETCURSEL, 0, 0);
        light_ = MakeToggle(hwnd, ID_LIGHT, L"Светлый фон", false);
        cstat_ = MakeLabel(hwnd, L"", col::muted, g_fontSmall);
        chart_ = MakePairChart(hwnd, ID_CHART);

        lblKeys_ = MakeLabel(hwnd, L"Ключи API:", col::muted);
        keyEx_ = MakeCombo(hwnd, ID_KEYEX);
        for (int i = 0; i < 6; ++i) {
            int n = (int)SendMessageW(keyEx_, CB_ADDSTRING, 0, (LPARAM)ExName(kEx[i]));
            SendMessageW(keyEx_, CB_SETITEMDATA, n, kEx[i]);
        }
        SendMessageW(keyEx_, CB_SETCURSEL, 0, 0);
        lblKey_ = MakeLabel(hwnd, L"key", col::muted);
        keyEdit_ = MakeEdit(hwnd, ID_KEY, L"");
        lblSecret_ = MakeLabel(hwnd, L"secret", col::muted);
        secEdit_ = MakeEdit(hwnd, ID_SECRET, L"");
        SendMessageW(secEdit_, EM_SETPASSWORDCHAR, (WPARAM)L'•', 0);
        lblPass_ = MakeLabel(hwnd, L"passphrase (OKX)", col::muted);
        passEdit_ = MakeEdit(hwnd, ID_PASS, L"");
        SendMessageW(passEdit_, EM_SETPASSWORDCHAR, (WPARAM)L'•', 0);
        saveKey_ = MakeButton(hwnd, ID_SAVEKEY, L"Сохранить", BTN_NORMAL);
        checkKey_ = MakeButton(hwnd, ID_CHECKKEY, L"Проверить", BTN_NORMAL);
        delKey_ = MakeButton(hwnd, ID_DELKEY, L"Удалить", BTN_NORMAL);
        keyStatus_ = MakeLabel(hwnd, L"Ключи хранятся зашифрованными (Windows DPAPI).", col::muted, g_fontSmall);

        capLog_ = MakeLabel(hwnd, L"Журнал", col::text, g_fontBold);
        log_ = MakeMemo(hwnd, ID_LOG);
        status_ = MakeLabel(hwnd, L"Нажми «Запустить». В бумажном режиме ничего не отправляется на биржу.", col::muted);

        ShowKeys(SelectedEx());
        UpdateCounts();
        UpdateChart();
    }

    void Layout(int w, int h) override {
        int pad = S(20);
        int bw = S(150);
        MoveWindow(title_, pad, S(14), w - 2 * pad - bw - S(260), S(36), TRUE);
        MoveWindow(reset_, w - pad - bw - S(240), S(14), S(110), S(38), TRUE);
        MoveWindow(closeAll_, w - pad - bw - S(120), S(14), S(110), S(38), TRUE);
        MoveWindow(start_, w - pad - bw, S(14), bw, S(38), TRUE);
        MoveWindow(hint_, pad, S(54), w - 2 * pad, S(52), TRUE);

        Flow f(pad, S(112), w - pad);
        f.Add(lblEx_);
        for (int i = 0; i < 6; ++i) f.Add(ex_[i], -1, i == 5 ? S(18) : 0);
        f.NewLine();
        for (int i = 0; i < 11; ++i) {
            if (newRow_[i] && i > 0) f.NewLine();
            if (before_[i]) f.Add(before_[i]);
            f.Add(edit_[i], S(width_[i]), after_[i] ? 0 : S(14));
            if (after_[i]) f.Add(after_[i], -1, S(14));
            if (i == 3) {
                f.Add(lblMode_);
                f.Add(mode_, S(150), S(14));
                f.Add(real_);
            }
        }

        int y = f.Bottom() + S(8);
        int segH = S(30), segW = S(120);
        MoveWindow(vpos_, pad, y, segW, segH, TRUE);
        MoveWindow(vtrades_, pad + segW + S(4), y, segW, segH, TRUE);
        MoveWindow(vorders_, pad + 2 * (segW + S(4)), y, segW, segH, TRUE);
        MoveWindow(realWarn_, pad + 3 * (segW + S(4)) + S(10), y + S(5), w - 2 * pad - 3 * (segW + S(4)), S(22), TRUE);
        y += segH + S(6);

        int statusH = S(24);
        int bottom = h - statusH - S(10);
        int avail = std::max(S(320), bottom - y);
        int keysH = S(58);
        int logH = std::max(S(50), std::min(S(100), avail * 16 / 100));
        int rest = avail - keysH - logH - S(14);
        int listH = std::max(S(110), std::min(S(240), rest * 34 / 100));
        int chartH = std::max(S(90), rest - listH - S(38));
        MoveWindow(pos_, pad, y, w - 2 * pad, listH, TRUE);
        MoveWindow(trades_, pad, y, w - 2 * pad, listH, TRUE);
        MoveWindow(orders_, pad, y, w - 2 * pad, listH, TRUE);
        y += listH + S(4);

        Flow g(pad, y, w - pad);
        g.Add(lblChart_);
        g.Add(tf_, S(110), S(10));
        g.Add(light_, -1, S(10));
        g.Add(cstat_, std::max(S(60), w - pad - g.x));
        int cy = g.Bottom() + S(4);
        MoveWindow(chart_, pad, cy, w - 2 * pad, chartH, TRUE);
        y = cy + chartH + S(6);

        Flow k(pad, y, w - pad);
        k.Add(lblKeys_);
        k.Add(keyEx_, S(120), S(10));
        k.Add(lblKey_);
        k.Add(keyEdit_, S(150));
        k.Add(lblSecret_);
        k.Add(secEdit_, S(150));
        k.Add(lblPass_);
        k.Add(passEdit_, S(120));
        k.Add(saveKey_, S(110));
        k.Add(checkKey_, S(110));
        k.Add(delKey_, S(100));
        y = k.Bottom() + S(2);
        MoveWindow(keyStatus_, pad, y, w - 2 * pad, S(18), TRUE);
        y += S(20);
        MoveWindow(capLog_, pad, y, S(120), S(20), TRUE);
        y += S(20);
        MoveWindow(log_, pad, y, w - 2 * pad, std::max(S(40), bottom - y), TRUE);
        MoveWindow(status_, pad, h - statusH - S(6), w - 2 * pad, statusH, TRUE);
    }

    void OnCommand(int id, int code, HWND ctl) override {
        if (id == ID_START && code == BN_CLICKED) {
            if (eng_.Running()) {
                eng_.Stop();
                SetText(start_, L"▶  Запустить");
                SetButtonKind(start_, BTN_PRIMARY);
                SetText(status_, L"Остановлено. Открытые позиции остаются в таблице.");
            } else {
                Apply();
                if (IsOn(real_)) {
                    if (MessageBoxW(GetAncestor(hwnd, GA_ROOT),
                                    Fmt(L"Включён БОЕВОЙ режим. Бот будет отправлять реальные рыночные ордера "
                                        L"на сумму до %.0f$ на ногу.\n\nПродолжить?",
                                        GetNum(edit_[7], 20))
                                        .c_str(),
                                    L"Реальная торговля", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
                        SetOn(real_, false);
                        UpdateRealWarn();
                        Apply();
                        return;
                    }
                }
                eng_.Start(hwnd);
                SetText(start_, L"■  Остановить");
                SetButtonKind(start_, BTN_DANGER);
                AppendLog(FmtTime(NowMs() / 1000.0) + (IsOn(real_) ? L"  СТАРТ: реальные ордера.\r\n"
                                                                  : L"  Старт: бумажный режим.\r\n"));
            }
            RefreshNav();
            return;
        }
        if (id == ID_CLOSEALL && code == BN_CLICKED) {
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.closeAll = true;
            }
            if (!eng_.Running()) SetText(status_, L"«Закрыть всё» сработает после запуска.");
            else SetText(status_, L"Закрываю все позиции рыночными ордерами…");
            return;
        }
        if (id == ID_RESET && code == BN_CLICKED) {
            if (eng_.Running()) {
                MessageBoxW(GetAncestor(hwnd, GA_ROOT), L"Сначала остановите бота, потом сбрасывайте позиции.",
                            L"Сброс", MB_OK | MB_ICONINFORMATION);
                return;
            }
            bool realOpen;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                realOpen = false;
                for (auto& p : eng_.pos)
                    if (p.real) realOpen = true;
            }
            if (realOpen) {
                MessageBoxW(GetAncestor(hwnd, GA_ROOT),
                            L"Есть открытые РЕАЛЬНЫЕ позиции. Сначала закройте их кнопкой «Закрыть всё» — сброс "
                            L"не должен скрывать настоящие позиции на бирже.",
                            L"Сброс", MB_OK | MB_ICONWARNING);
                return;
            }
            if (MessageBoxW(GetAncestor(hwnd, GA_ROOT), L"Удалить открытые бумажные позиции и историю сделок?",
                            L"Сброс", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.pos.clear();
                eng_.trades.clear();
                eng_.orders.clear();
            }
            SaveState(true);
            AppendLog(FmtTime(NowMs() / 1000.0) + L"  Сброшено: позиции и история сделок.\r\n");
            Refresh();
            return;
        }
        if (id == ID_REAL && code == BN_CLICKED) {
            if (eng_.Running()) {  // режим меняется только на остановленном боте
                SetOn(real_, !IsOn(real_));
                MessageBoxW(GetAncestor(hwnd, GA_ROOT),
                            L"Сначала остановите бота: переключать бумажный и боевой режим на ходу нельзя.",
                            L"Режим", MB_OK | MB_ICONINFORMATION);
                return;
            }
            if (IsOn(real_)) {
                if (MessageBoxW(GetAncestor(hwnd, GA_ROOT),
                                L"Включить РЕАЛЬНУЮ торговлю?\n\nОрдера будут уходить на биржу с вашими ключами. "
                                L"Программа не отправляет ордера, пока не нажата эта галочка, но ошибка в настройках "
                                L"или в объёме может стоить денег. Начните с минимальной суммы.",
                                L"Реальная торговля", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
                    SetOn(real_, false);
                } else {
                    AppendLog(FmtTime(NowMs() / 1000.0) + L"  ВНИМАНИЕ: включён боевой режим.\r\n");
                }
            }
            UpdateRealWarn();
            Apply();
            return;
        }
        if ((id == ID_VPOS || id == ID_VTRADES || id == ID_VORDERS) && code == BN_CLICKED) {
            SetView(id == ID_VTRADES ? 1 : id == ID_VORDERS ? 2 : 0);
            return;
        }
        if (id == ID_KEYEX && code == CBN_SELCHANGE) {
            ShowKeys(SelectedEx());
            return;
        }
        if (id == ID_SAVEKEY && code == BN_CLICKED) {
            ApiCreds c;
            c.key = U8(GetText(keyEdit_));
            c.secret = U8(GetText(secEdit_));
            c.pass = U8(GetText(passEdit_));
            if (c.key.empty() || c.secret.empty()) {
                SetText(keyStatus_, L"Нужны и key, и secret.");
                SetLabelColor(keyStatus_, col::yellow);
                return;
            }
            std::string err;
            if (ApiSaveCreds(SelectedEx(), c, err)) {
                SetText(keyStatus_, Fmt(L"Ключи %ls сохранены зашифрованными.", ExName(SelectedEx())));
                SetLabelColor(keyStatus_, col::green);
            } else {
                SetText(keyStatus_, W(err));
                SetLabelColor(keyStatus_, col::red);
            }
            return;
        }
        if (id == ID_DELKEY && code == BN_CLICKED) {
            ApiClearCreds(SelectedEx());
            ShowKeys(SelectedEx());
            SetText(keyStatus_, Fmt(L"Ключи %ls удалены.", ExName(SelectedEx())));
            SetLabelColor(keyStatus_, col::muted);
            return;
        }
        if (id == ID_CHECKKEY && code == BN_CLICKED) {
            CheckKeys(SelectedEx());
            return;
        }
        if (id == ID_MODE && code == CBN_SELCHANGE) {
            Apply();
            Refresh();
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
        if ((id >= ID_ENTRY && id <= ID_INT && code == EN_CHANGE) || (id >= ID_EX0 && id <= ID_EX0 + 5 && code == BN_CLICKED)) {
            Apply();
        }
    }

    void OnSelect(int listId) override {
        if (listId != ID_PLIST && listId != ID_TLIST) return;
        ListModel* m = listId == ID_PLIST ? &posModel_ : &tradeModel_;
        selRow_ = m->selectedKey;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            eng_.watchKey = ItemOfRow(selRow_);
        }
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
        if (msg == WM_APP_API_KEYS) {
            std::wstring text;
            bool ok = false;
            {
                std::lock_guard<std::mutex> lk(balMx_);
                text = balText_;
                ok = balOk_;
            }
            SetText(keyStatus_, text);
            SetLabelColor(keyStatus_, ok ? col::green : col::red);
            return;
        }
        if (msg != WM_APP_API) return;
        std::wstring st, errs, logAdd;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            for (auto& l : eng_.newLog) logAdd += l + L"\r\n";
            eng_.newLog.clear();
            st = eng_.status;
            errs = eng_.errors;
        }
        if (!logAdd.empty()) AppendLog(logAdd);
        Refresh();
        if (!st.empty()) {
            if (!errs.empty()) {
                SetText(status_, st + L"  ·  Проблемы: " + errs);
                SetLabelColor(status_, col::yellow);
            } else {
                SetText(status_, st);
                SetLabelColor(status_, col::muted);
            }
        }
        double now = NowMs() / 1000.0;
        std::string key = ItemOfRow(selRow_);
        if (!key.empty() && !loader_.busy) {
            int tf = Tf();
            double every = tf <= 1 ? 15 : tf <= 5 ? 30 : 60;
            if (shown_.key != key || shown_.tf != tf || now - lastRequest_ >= every) RequestChart();
        }
        UpdateChart();
        if (now - lastSave_ >= 60) SaveState();
    }

    bool IsRunning() override { return eng_.Running(); }
    void Stop() override {
        eng_.Stop();
        SaveState(true);
    }

    void Save() override {
        const wchar_t* sec = L"api";
        for (int i = 0; i < 6; ++i) IniSaveToggle(sec, Fmt(L"ex%d", kEx[i]).c_str(), ex_[i]);
        static const wchar_t* keys[] = {L"entry", L"maxEntry", L"hold", L"exit", L"maxHold", L"minVolume",
                                        L"capital", L"maxOrder", L"maxPositions", L"fee", L"interval"};
        for (int i = 0; i < 11; ++i) IniSaveEdit(sec, keys[i], edit_[i]);
        IniPut(sec, L"mode", Fmt(L"%d", Mode()));
        IniPut(sec, L"chartTf", Fmt(L"%d", (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0)));
        IniSaveToggle(sec, L"chartLight", light_);
        IniPut(sec, L"real", L"0");  // боевой режим никогда не включается сам после перезапуска
        IniPut(sec, L"view", view_ == 1 ? L"trades" : view_ == 2 ? L"orders" : L"pos");
        SaveState(true);
    }

    void Load() override {
        const wchar_t* sec = L"api";
        // по умолчанию включены все шесть бирж
        for (int i = 0; i < 6; ++i) SetOn(ex_[i], true);
        for (int i = 0; i < 6; ++i) IniLoadToggle(sec, Fmt(L"ex%d", kEx[i]).c_str(), ex_[i]);
        static const wchar_t* keys[] = {L"entry", L"maxEntry", L"hold", L"exit", L"maxHold", L"minVolume",
                                        L"capital", L"maxOrder", L"maxPositions", L"fee", L"interval"};
        for (int i = 0; i < 11; ++i) IniLoadEdit(sec, keys[i], edit_[i]);
        int m = _wtoi(IniGet(sec, L"mode", L"0").c_str());
        SendMessageW(mode_, CB_SETCURSEL, m == M_CLOSE ? M_CLOSE : M_CUR, 0);
        int t = _wtoi(IniGet(sec, L"chartTf", L"0").c_str());
        if (t >= 0 && t < 4) SendMessageW(tf_, CB_SETCURSEL, t, 0);
        IniLoadToggle(sec, L"chartLight", light_);
        SetOn(real_, false);
        Apply();
        LoadState();
        std::wstring v = IniGet(sec, L"view", L"pos");
        SetView(v == L"trades" ? 1 : v == L"orders" ? 2 : 0);
        UpdateRealWarn();
        UpdateCounts();
        UpdateChart();
    }

private:
    Engine eng_;
    ListModel posModel_, tradeModel_, orderModel_;
    int view_ = 0;
    double lastSave_ = 0;
    HWND title_, hint_, start_, closeAll_, reset_;
    HWND lblEx_, ex_[6];
    HWND before_[11], edit_[11], after_[11], lblMode_, mode_, real_, realWarn_;
    bool newRow_[11] = {};
    int width_[11] = {};
    HWND vpos_, vtrades_, vorders_;
    HWND pos_, trades_, orders_;
    HWND lblKeys_, keyEx_, lblKey_, keyEdit_, lblSecret_, secEdit_, lblPass_, passEdit_, saveKey_, checkKey_, delKey_,
        keyStatus_;
    HWND capLog_, log_, status_;
    HWND lblChart_, tf_, light_, cstat_, chart_;

    // график выбранной связки
    struct ChartLoad {
        std::string key;
        int tf = 1;
        std::vector<Candle> buy, sell;
        std::string errB, errS;
    };
    BgLoader<ChartLoad> loader_;
    ChartLoad shown_;
    std::string selRow_;  // "<ключ связки>@<время входа>"
    double loadedAt_ = 0, lastRequest_ = 0;

    std::mutex balMx_;
    std::wstring balText_;
    bool balOk_ = false;

    int Mode() { return SendMessageW(mode_, CB_GETCURSEL, 0, 0) == M_CLOSE ? M_CLOSE : M_CUR; }

    int SelectedEx() {
        int i = (int)SendMessageW(keyEx_, CB_GETCURSEL, 0, 0);
        int e = i >= 0 ? (int)SendMessageW(keyEx_, CB_GETITEMDATA, i, 0) : EX_BINGX;
        return (e >= 0 && e < EX_COUNT) ? e : EX_BINGX;
    }

    int Tf() {
        int i = (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0);
        static const int k[] = {1, 5, 15, 60};
        return k[(i >= 0 && i < 4) ? i : 0];
    }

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
        int kind;
        Leg buy, sell;
        std::wstring cs;
        double opened = 0;
        size_t at = selRow_.rfind('@');
        if (at != std::string::npos) opened = atof(selRow_.c_str() + at + 1);
        if (!ParseKey(key, kind, buy, sell, base)) {
            d.message = L"Выбери позицию или сделку — здесь появится график связки и её спред";
            SetText(cstat_, L"");
            PairChartSet(chart_, d);
            return;
        }
        d.coin = W(base);
        d.buyLeg = LegName(buy);
        d.sellLeg = LegName(sell);
        d.buyWord = buy.spot ? L"КУПИТЬ" : L"ЛОНГ";
        d.sellWord = sell.spot ? L"ПРОДАТЬ" : L"ШОРТ";
        d.spreadTitle = BuyAction(buy) + L"  →  " + SellAction(sell);
        d.candleLeg = d.buyLeg;

        std::vector<BookPoint> book;
        double exitThr = 0.2;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            exitThr = eng_.settings.exit;
            auto lv = eng_.live.find(key);
            if (lv != eng_.live.end()) {
                d.buyPrice = lv->second.buyAsk;
                d.sellPrice = lv->second.sellBid;
                d.liveSpread = lv->second.spread;
            }
            auto bk = eng_.book.find(key);
            if (bk != eng_.book.end()) book.assign(bk->second.begin(), bk->second.end());
            for (const auto& p : eng_.pos)
                if (p.key == key && (long long)p.openedAt == (long long)opened) {
                    d.marks.push_back({p.openedAt, Fmt(L"вход %.2f%%", p.entrySpread), RGB(22, 163, 74)});
                    d.note = Fmt(L"в сделке %ls  ·  %+.2f$", FmtDuration(NowMs() / 1000.0 - p.openedAt).c_str(),
                                 p.pnl);
                }
            for (const auto& t : eng_.trades)
                if (t.key == key && (long long)t.openedAt == (long long)opened) {
                    d.marks.push_back({t.openedAt, Fmt(L"вход %.2f%%", t.entrySpread), RGB(22, 163, 74)});
                    d.marks.push_back({t.closedAt, Fmt(L"выход %.2f%%", t.exitSpread), RGB(220, 38, 38)});
                    d.note = Fmt(L"итог %+.2f$  ·  %ls", t.pnl, ReasonText(t.reason));
                }
        }
        d.levels.push_back({exitThr, Fmt(L"выход %.2f%%", exitThr), RGB(234, 179, 8)});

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
        PairChartSet(chart_, d);
    }

    void ShowKeys(int ex) {
        ApiCreds c = ApiLoadCreds(ex);
        SetText(keyEdit_, W(c.key));
        SetText(secEdit_, W(c.secret));
        SetText(passEdit_, W(c.pass));
        SetText(keyStatus_, c.Set() ? Fmt(L"Ключи %ls сохранены. Можно проверить доступ.", ExName(ex))
                                    : Fmt(L"Ключи %ls не заданы.", ExName(ex)));
        SetLabelColor(keyStatus_, c.Set() ? col::muted : col::muted);
    }

    void CheckKeys(int ex) {
        SetText(keyStatus_, L"Проверяю ключи и загружаю баланс…");
        SetLabelColor(keyStatus_, col::muted);
        HWND target = hwnd;
        std::thread([this, ex, target] {
            std::vector<ApiBalance> b;
            std::string err;
            bool ok = ApiBalances(ex, b, err);
            std::wstring text;
            if (!ok) {
                text = Fmt(L"%ls: %ls", ExName(ex), W(err).c_str());
            } else {
                std::wstring t = Fmt(L"%ls: доступ есть. ", ExName(ex));
                int shown = 0;
                for (auto& x : b) {
                    if (shown >= 5) break;
                    if (x.total <= 0) continue;
                    t += Fmt(L"%ls %ls  ", W(x.asset).c_str(), FmtPrice(x.total).c_str());
                    ++shown;
                }
                if (shown == 0) t += L"суммы на счетах нулевые.";
                text = t;
            }
            {
                std::lock_guard<std::mutex> lk(balMx_);
                balText_ = text;
                balOk_ = ok;
            }
            PostMessageW(target, WM_APP_API_KEYS, 0, 0);
        }).detach();
    }

    void SetView(int v) {
        view_ = v;
        SetButtonKind(vpos_, v == 0 ? BTN_PRIMARY : BTN_NORMAL);
        SetButtonKind(vtrades_, v == 1 ? BTN_PRIMARY : BTN_NORMAL);
        SetButtonKind(vorders_, v == 2 ? BTN_PRIMARY : BTN_NORMAL);
        ShowWindow(pos_, v == 0 ? SW_SHOW : SW_HIDE);
        ShowWindow(trades_, v == 1 ? SW_SHOW : SW_HIDE);
        ShowWindow(orders_, v == 2 ? SW_SHOW : SW_HIDE);
        Refresh();
    }

    void UpdateRealWarn() {
        if (IsOn(real_)) {
            SetText(realWarn_, L"БОЕВОЙ РЕЖИМ: ордера уходят на биржу");
            SetLabelColor(realWarn_, col::red);
        } else {
            SetText(realWarn_, L"Бумажный режим: ордера не отправляются");
            SetLabelColor(realWarn_, col::muted);
        }
    }

    void UpdateCounts() {
        int nReal = 0;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            for (auto& p : eng_.pos)
                if (p.real) ++nReal;
        }
        if (nReal > 0 && !eng_.Running()) {
            SetText(status_, Fmt(L"Внимание: открытых реальных позиций — %d. Проверь их на бирже.", nReal));
            SetLabelColor(status_, col::yellow);
        }
    }

    void Apply() {
        Settings s;
        for (int i = 0; i < 6; ++i) s.ex[kEx[i]] = IsOn(ex_[i]);
        s.entry = GetNum(edit_[0], 1);
        s.maxEntry = GetNum(edit_[1], 20);
        s.hold = std::max(0, (int)GetNum(edit_[2], 6));
        s.exit = GetNum(edit_[3], 0.2);
        s.maxHoldH = std::max(0.0, GetNum(edit_[4], 24));
        s.minVol = GetNum(edit_[5], 50000);
        s.capital = std::max(1.0, GetNum(edit_[6], 100));
        s.maxOrder = std::max(0.0, GetNum(edit_[7], 20));
        s.maxPos = std::max(1, (int)GetNum(edit_[8], 5));
        s.fee = std::max(0.0, GetNum(edit_[9], 0.1));
        s.interval = std::max(2, (int)GetNum(edit_[10], 3));
        s.mode = Mode();
        s.real = IsOn(real_);
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.settings = s;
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

    void Refresh() {
        double now = NowMs() / 1000.0;
        posModel_.rows.clear();
        tradeModel_.rows.clear();
        orderModel_.rows.clear();
        std::wstring st;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            for (const auto& p : eng_.pos) {
                ListRow r;
                r.key = RowKey(p.key, p.openedAt);
                double pct = p.pnl / std::max(1e-9, p.margin) * 100.0;
                auto pc = [](double v) { return std::isnan(v) ? std::wstring(L"—") : Fmt(L"%.2f%%", v); };
                r.cells = {W(p.base),
                           PairText(p.buy, p.sell),
                           Fmt(L"%.2f%%", p.entrySpread),
                           pc(p.curSpread),
                           pc(p.closeSpread),
                           Fmt(L"%+.2f", p.pnl),
                           Fmt(L"%+.2f%%", pct),
                           p.real ? L"реал" : L"бумага",
                           W(p.state),
                           FmtDuration(now - p.openedAt)};
                r.sort = {NAN, NAN, p.entrySpread, p.curSpread, p.closeSpread, p.pnl, pct, NAN, NAN,
                          now - p.openedAt};
                r.cellColor[3] = !std::isnan(p.curSpread) && p.curSpread <= p.entrySpread ? col::green : col::text;
                r.cellColor[5] = r.cellColor[6] = p.pnl >= 0 ? col::green : col::red;
                r.cellColor[7] = p.real ? col::red : col::muted;
                r.cellColor[8] = p.state == "открыта" ? col::muted : col::yellow;
                posModel_.rows.push_back(std::move(r));
            }
            for (const auto& t : eng_.trades) {
                ListRow r;
                r.key = RowKey(t.key, t.openedAt);
                r.cells = {W(t.base),
                           PairText(t.buy, t.sell),
                           Fmt(L"%.2f%%", t.entrySpread),
                           Fmt(L"%.2f%%", t.exitSpread),
                           FmtTime(t.openedAt, true),
                           FmtDuration(t.closedAt - t.openedAt),
                           Fmt(L"%.2f", t.fees),
                           Fmt(L"%+.2f", t.pnl),
                           ReasonText(t.reason),
                           t.real ? L"реал" : L"бумага"};
                r.sort = {NAN, NAN, t.entrySpread, t.exitSpread, t.openedAt, t.closedAt - t.openedAt, t.fees, t.pnl,
                          NAN, NAN};
                r.cellColor[7] = t.pnl >= 0 ? col::green : col::red;
                r.cellColor[9] = t.real ? col::red : col::muted;
                tradeModel_.rows.push_back(std::move(r));
            }
            for (const auto& o : eng_.orders) {
                ListRow r;
                r.key = RowKey(std::to_string(o.ex), o.t) + o.side;
                r.cells = {FmtTime(o.t), ExName(o.ex), W(o.what), W(o.side),
                           o.ok ? L"OK · " + W(o.result) : W(o.result)};
                r.sort = {o.t, NAN, NAN, NAN, NAN};
                r.cellColor[4] = o.ok ? col::green : col::red;
                orderModel_.rows.push_back(std::move(r));
            }
            st = eng_.status;
        }
        ListApply(pos_);
        if (view_ == 1) ListApply(trades_);
        if (view_ == 2) ListApply(orders_);
        SetText(vpos_, Fmt(L"Позиции · %d", (int)posModel_.rows.size()));
        SetText(vtrades_, Fmt(L"Сделки · %d", (int)tradeModel_.rows.size()));
        SetText(vorders_, Fmt(L"Ордера · %d", (int)orderModel_.rows.size()));
    }

    // --- сохранение истории и позиций
    void SaveState(bool force = false) {
        lastSave_ = NowMs() / 1000.0;
        std::vector<std::string> tl, ol;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            (void)force;
            char buf[512];
            for (const auto& t : eng_.trades) {
                snprintf(buf, sizeof buf,
                         "%.0f,%.0f,%s,%d,%s,%s,%.10g,%.10g,%.10g,%.10g,%.10g,%.4f,%.4f,%.6f,%.6f,%d,%d", t.openedAt,
                         t.closedAt, t.base.c_str(), t.kind, LegCode(t.buy).c_str(), LegCode(t.sell).c_str(), t.qty,
                         t.entryBuy, t.entrySell, t.exitBuy, t.exitSell, t.entrySpread, t.exitSpread, t.fees, t.pnl,
                         t.reason, t.real ? 1 : 0);
                tl.push_back(buf);
            }
            for (const auto& p : eng_.pos) {
                snprintf(buf, sizeof buf, "%.0f,%s,%d,%s,%s,%.10g,%.10g,%.10g,%.4f,%.4f,%d,%s", p.openedAt, p.base.c_str(),
                         p.kind, LegCode(p.buy).c_str(), LegCode(p.sell).c_str(), p.qty, p.entryBuy, p.entrySell,
                         p.entrySpread, p.feePct, p.real ? 1 : 0, p.state.c_str());
                ol.push_back(buf);
            }
        }
        WriteCsvRows(HistoryFile(L"api_trades.csv"), kTradesHeader, tl);
        WriteCsvRows(HistoryFile(L"api_open.csv"), kOpenHeader, ol);
    }

    void LoadState() {
        std::vector<std::vector<std::string>> tr, op;
        ReadCsvRows(HistoryFile(L"api_trades.csv"), tr);
        ReadCsvRows(HistoryFile(L"api_open.csv"), op);
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.trades.clear();
        eng_.pos.clear();
        int skippedReal = 0;
        for (auto& c : tr) {
            if (c.size() < 16) continue;
            Trade t;
            t.openedAt = atof(c[0].c_str());
            t.closedAt = atof(c[1].c_str());
            t.base = c[2];
            t.kind = atoi(c[3].c_str());
            if (t.openedAt <= 0 || t.base.empty() || t.kind < 0 || t.kind >= K_COUNT || !ParseLeg(c[4], t.buy) ||
                !ParseLeg(c[5], t.sell))
                continue;
            t.qty = atof(c[6].c_str());
            t.entryBuy = atof(c[7].c_str());
            t.entrySell = atof(c[8].c_str());
            t.exitBuy = atof(c[9].c_str());
            t.exitSell = atof(c[10].c_str());
            t.entrySpread = atof(c[11].c_str());
            t.exitSpread = atof(c[12].c_str());
            t.fees = atof(c[13].c_str());
            t.pnl = atof(c[14].c_str());
            t.reason = std::max(0, std::min(3, atoi(c[15].c_str())));
            t.real = c.size() > 16 && c[16] == "1";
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
            p.qty = atof(c[5].c_str());
            p.entryBuy = atof(c[6].c_str());
            p.entrySell = atof(c[7].c_str());
            p.entrySpread = atof(c[8].c_str());
            p.feePct = atof(c[9].c_str());
            p.real = c.size() > 10 && c[10] == "1";
            p.state = c.size() > 11 ? c[11] : "открыта";
            p.key = MakeKey(p.kind, p.buy, p.sell, p.base);
            if (p.qty <= 0 || p.entryBuy <= 0 || p.entrySell <= 0) continue;
            p.margin = p.qty * (p.entryBuy + p.entrySell);
            if (p.real) {
                // реальные позиции после перезапуска не берём в управление: их мог закрыть человек
                ++skippedReal;
                continue;
            }
            p.fees = p.feePct / 100.0 * p.qty * (p.entryBuy + p.entrySell + p.entryBuy + p.entrySell);
            p.pnl = -p.fees;
            eng_.pos.push_back(p);
        }
        if (skippedReal > 0) {
            eng_.newLog.push_back(Fmt(L"%ls  В файле было реальных позиций: %d — в управление не взяты, проверь их на бирже.",
                                      FmtTime(NowMs() / 1000.0).c_str(), skippedReal));
        }
    }
};

}  // namespace

Page* CreateApiPage() { return new ApiPage(); }
