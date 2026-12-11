// Раздел «Фандинг»: переписанный global_funding_scanner.py (только симуляция, без реальных ордеров).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "history.h"
#include "net.h"
#include "pages.h"
#include "pairchart.h"

namespace {

struct Settings {
    bool ex[EX_COUNT] = {true, true, true, true, true, true, true, true};
    double entry = 0.1, exit = 0.02, minVol = 1000000, size = 20;
    int maxPos = 3, interval = 10;
};

struct Opp {
    int ex = 0;
    std::string base;
    double rate = 0;  // %
    double intervalH = 8;
    long long nextMs = 0;
    double vol = 0;
    bool hasSpot = false;
};

struct Position {
    int ex = 0;
    std::string base;
    double entryRate = 0, curRate = 0, size = 0, openedAt = 0, income = 0;
    long long nextMs = 0;
    double intervalH = 8;
    int payouts = 0;
};

// История: монета была выше порога входа с start по end (перерывы короче kMergeSec склеиваются)
struct Episode {
    int ex = 0;
    std::string base;
    double start = 0, end = 0, maxRate = 0, lastRate = 0, intervalH = 8;
    bool hasSpot = false, active = false;
};
// Закрытая сделка симуляции
struct Closed {
    int ex = 0;
    std::string base;
    double openedAt = 0, closedAt = 0, entryRate = 0, exitRate = 0, income = 0;
    int payouts = 0;
};
const double kMergeSec = 900;
const size_t kHistMax = 5000, kClosedMax = 2000;

std::string ItemKey(int ex, const std::string& base) { return std::to_string(ex) + "|" + base; }
bool ParseItem(const std::string& key, int& ex, std::string& base) {
    size_t p = key.find('|');
    if (p == std::string::npos || p == 0) return false;
    ex = atoi(key.substr(0, p).c_str());
    base = key.substr(p + 1);
    return ex >= 0 && ex < EX_COUNT && !base.empty();
}

struct Live {
    double rate = NAN;  // %
    double intervalH = 8;
    long long nextMs = 0;
};

class Engine {
public:
    std::mutex mx;
    Settings settings;
    std::vector<Opp> opps;
    std::vector<Position> positions;
    std::vector<std::wstring> newLog;  // UI забирает и очищает
    std::wstring status, errors;
    double closedIncome = 0;
    int closedCount = 0;
    // история (под mx)
    std::deque<Episode> history;
    std::deque<Closed> closed;
    bool histDirty = false;
    std::unordered_map<std::string, Live> live;  // текущие ставки всех монет: "биржа|монета"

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
        std::lock_guard<std::mutex> lk(mx);
        for (auto& e : history) e.active = false;
    }
    void Reset() {
        std::lock_guard<std::mutex> lk(mx);
        positions.clear();
        closedIncome = 0;
        closedCount = 0;
        newLog.push_back(L"Симуляция сброшена.");
    }
    // под mx
    void AddEpisode(const Episode& e) {
        history.push_back(e);
        lastEp_[ItemKey(e.ex, e.base)] = histFirst_ + (long long)history.size() - 1;
        while (history.size() > kHistMax) {
            auto it = lastEp_.find(ItemKey(history.front().ex, history.front().base));
            if (it != lastEp_.end() && it->second == histFirst_) lastEp_.erase(it);
            history.pop_front();
            ++histFirst_;
        }
        histDirty = true;
    }
    void AddClosed(const Closed& c) {
        closed.push_back(c);
        while (closed.size() > kClosedMax) closed.pop_front();
        histDirty = true;
    }
    void ClearHistory() {
        history.clear();
        closed.clear();
        lastEp_.clear();
        histFirst_ = 0;
        histDirty = true;
    }

private:
    std::atomic<bool> running_{false};
    std::atomic<int> gen_{0};
    HWND notify_ = nullptr;
    long long histFirst_ = 0;
    std::unordered_map<std::string, long long> lastEp_;

    void Log(const std::wstring& s) { newLog.push_back(FmtTime(NowMs() / 1000.0) + L"  " + s); }

    void Loop(int gen) {
        while (gen_ == gen) {
            Cycle(gen);
            int interval;
            {
                std::lock_guard<std::mutex> lk(mx);
                interval = std::max(3, settings.interval);
            }
            for (int i = 0; i < interval * 10 && gen_ == gen; ++i) Sleep(100);
        }
    }

    void Cycle(int gen) {
        Settings s;
        {
            std::lock_guard<std::mutex> lk(mx);
            s = settings;
        }
        std::vector<FundingRow> rows[EX_COUNT];
        Market spot[EX_COUNT];
        std::string errF[EX_COUNT], errS[EX_COUNT];
        std::vector<std::thread> ts;
        for (int e = 0; e < EX_COUNT; ++e) {
            if (!s.ex[e]) continue;
            ts.emplace_back([&, e] { FetchFunding(e, rows[e], errF[e]); });
            ts.emplace_back([&, e] { FetchSpot(e, spot[e], errS[e]); });
        }
        for (auto& t : ts) t.join();
        if (gen_ != gen) return;

        long long nowMs = NowMs();
        double now = nowMs / 1000.0;
        std::vector<Opp> found;
        for (int e = 0; e < EX_COUNT; ++e)
            for (auto& r : rows[e]) {
                double pct = r.rate * 100.0;
                if (pct < s.entry || r.vol < s.minVol) continue;
                Opp o;
                o.ex = e;
                o.base = r.base;
                o.rate = pct;
                o.intervalH = r.intervalH > 0 ? r.intervalH : 8;
                o.nextMs = r.nextMs;
                o.vol = r.vol;
                o.hasSpot = spot[e].count(r.base) > 0;
                found.push_back(o);
            }
        std::sort(found.begin(), found.end(), [](const Opp& a, const Opp& b) { return a.rate > b.rate; });

        std::wstring errs;
        for (int e = 0; e < EX_COUNT; ++e)
            if (!errF[e].empty()) errs += std::wstring(ExName(e)) + L": " + W(errF[e]) + L".  ";

        std::lock_guard<std::mutex> lk(mx);
        for (int e = 0; e < EX_COUNT; ++e)
            for (auto& r : rows[e]) {
                Live& l = live[ItemKey(e, r.base)];
                l.rate = r.rate * 100.0;
                if (r.intervalH > 0) l.intervalH = r.intervalH;
                l.nextMs = r.nextMs;
            }
        // 1. Открытые позиции: начисляем выплаты и проверяем выход
        for (size_t i = 0; i < positions.size();) {
            Position& p = positions[i];
            const FundingRow* cur = nullptr;
            if (s.ex[p.ex])
                for (auto& r : rows[p.ex])
                    if (r.base == p.base) {
                        cur = &r;
                        break;
                    }
            if (!cur) {
                ++i;
                continue;
            }
            if (p.nextMs > 0 && nowMs >= p.nextMs) {
                double pay = p.size * p.curRate / 100.0;
                p.income += pay;
                p.payouts++;
                Log(Fmt(L"Выплата фандинга: %ls %ls  %+.4f$ (ставка %.4f%%)", ExName(p.ex), W(p.base).c_str(), pay,
                        p.curRate));
                long long step = (long long)(p.intervalH * 3600000.0);
                p.nextMs = cur->nextMs > nowMs ? cur->nextMs : p.nextMs + std::max(step, 3600000LL);
            }
            p.curRate = cur->rate * 100.0;
            if (cur->intervalH > 0) p.intervalH = cur->intervalH;
            if (p.curRate <= s.exit) {
                Log(Fmt(L"ВЫХОД: %ls %ls — фандинг упал до %.4f%%. Итог позиции: %+.4f$ за %d выплат(ы).", ExName(p.ex),
                        W(p.base).c_str(), p.curRate, p.income, p.payouts));
                closedIncome += p.income;
                closedCount++;
                Closed c;
                c.ex = p.ex;
                c.base = p.base;
                c.openedAt = p.openedAt;
                c.closedAt = now;
                c.entryRate = p.entryRate;
                c.exitRate = p.curRate;
                c.income = p.income;
                c.payouts = p.payouts;
                AddClosed(c);
                positions.erase(positions.begin() + i);
                continue;
            }
            ++i;
        }
        // 2. Новые входы
        for (auto& o : found) {
            if ((int)positions.size() >= s.maxPos) break;
            if (!o.hasSpot) continue;  // без спота нельзя захеджировать
            bool exists = false;
            for (auto& p : positions)
                if (p.ex == o.ex && p.base == o.base) exists = true;
            if (exists) continue;
            Position p;
            p.ex = o.ex;
            p.base = o.base;
            p.entryRate = p.curRate = o.rate;
            p.size = s.size;
            p.openedAt = now;
            p.nextMs = o.nextMs;
            p.intervalH = o.intervalH;
            positions.push_back(p);
            Log(Fmt(L"ВХОД (симуляция): %ls %ls — купить спот на %.0f$ + шорт фьючерса 1x. Фандинг %.4f%%.",
                    ExName(o.ex), W(o.base).c_str(), s.size, o.rate));
        }
        // 3. История монет выше порога
        std::unordered_map<std::string, bool> inNow;
        for (auto& o : found) {
            std::string k = ItemKey(o.ex, o.base);
            inNow[k] = true;
            Episode* ep = nullptr;
            auto it = lastEp_.find(k);
            if (it != lastEp_.end() && it->second >= histFirst_) {
                Episode& e = history[(size_t)(it->second - histFirst_)];
                if (e.active || now - e.end <= kMergeSec) ep = &e;
            }
            if (!ep) {
                Episode e;
                e.ex = o.ex;
                e.base = o.base;
                e.start = now;
                e.maxRate = o.rate;
                AddEpisode(e);
                ep = &history.back();
            }
            ep->active = true;
            ep->end = now;
            ep->lastRate = o.rate;
            ep->maxRate = std::max(ep->maxRate, o.rate);
            ep->intervalH = o.intervalH;
            ep->hasSpot = o.hasSpot;
        }
        for (auto& e : history)
            if (e.active && !inNow.count(ItemKey(e.ex, e.base))) e.active = false;
        if (!found.empty()) histDirty = true;

        opps = found;
        errors = errs;
        double open = 0;
        for (auto& p : positions) open += p.income;
        status = Fmt(L"Обновлено в %ls  ·  монет с фандингом ≥ %.3f%%: %d  ·  позиций: %d/%d  ·  доход симуляции: %+.4f$",
                     FmtTime(now).c_str(), s.entry, (int)found.size(), (int)positions.size(), s.maxPos,
                     open + closedIncome);
        PostMessageW(notify_, WM_APP_FUNDING, 0, 0);
    }
};

enum {
    ID_START = 200,
    ID_RESET,
    ID_EX0 = 202,  // по одной на биржу
    ID_ENTRY = 210,
    ID_EXIT,
    ID_VOL,
    ID_MAXPOS,
    ID_SIZE,
    ID_INT,
    ID_LIST = 220,
    ID_POS,
    ID_LOG,
    ID_HLIST,
    ID_CLIST,
    ID_CHART,
    ID_TF,
    ID_LIGHT,
    ID_VNOW = 230,
    ID_VHIST,
    ID_HCLEAR,
};

static_assert(ID_EX0 + EX_COUNT <= ID_ENTRY, "номера галочек бирж налезают на поля настроек");
const int kTf[] = {5, 15, 60};
const char* kHistHeader = "start,end,exchange,coin,max_rate_pct,last_rate_pct,interval_h,has_spot";
const char* kClosedHeader = "opened,closed,exchange,coin,entry_rate_pct,exit_rate_pct,payouts,income_usd";

struct ChartLoad {
    std::string key;
    int tf = 60;
    std::vector<Candle> candles;
    std::vector<FundingPoint> points;
    std::string errC, errF;
};

class FundingPage : public Page {
public:
    const wchar_t* Name() override { return L"Фандинг-бот"; }

    void Create() override {
        title_ = MakeLabel(hwnd, L"Фандинг-бот (симуляция)", col::text, g_fontTitle);
        hint_ = MakeLabel(hwnd,
                          L"Если фандинг положительный, держатели шорта получают выплаты. Схема: купить монету на споте и "
                          L"открыть такой же шорт на фьючерсе той же биржи — цена не влияет, а фандинг капает. "
                          L"Бот сам «входит», когда ставка выше порога, и «выходит», когда падает. Деньги не тратятся.",
                          col::muted, g_font, 0, true);
        start_ = MakeButton(hwnd, ID_START, L"▶  Запустить", BTN_PRIMARY);
        reset_ = MakeButton(hwnd, ID_RESET, L"Сбросить", BTN_NORMAL);

        lblEx_ = MakeLabel(hwnd, L"Биржи:", col::muted);
        for (int e = 0; e < EX_COUNT; ++e) ex_[e] = MakeToggle(hwnd, ID_EX0 + e, ExName(e), true);
        l1_ = MakeLabel(hwnd, L"Входить от", col::muted);
        entry_ = MakeEdit(hwnd, ID_ENTRY, L"0.1");
        l2_ = MakeLabel(hwnd, L"%   выходить ниже", col::muted);
        exit_ = MakeEdit(hwnd, ID_EXIT, L"0.02");
        l3_ = MakeLabel(hwnd, L"%", col::muted);
        l4_ = MakeLabel(hwnd, L"Объём 24ч от $", col::muted);
        vol_ = MakeEdit(hwnd, ID_VOL, L"1000000");
        l5_ = MakeLabel(hwnd, L"Макс. позиций", col::muted);
        maxPos_ = MakeEdit(hwnd, ID_MAXPOS, L"3");
        l6_ = MakeLabel(hwnd, L"Размер позиции $", col::muted);
        size_ = MakeEdit(hwnd, ID_SIZE, L"20");
        l7_ = MakeLabel(hwnd, L"Обновлять каждые", col::muted);
        int_ = MakeEdit(hwnd, ID_INT, L"10");
        l8_ = MakeLabel(hwnd, L"сек", col::muted);

        vnow_ = MakeButton(hwnd, ID_VNOW, L"Сейчас", BTN_PRIMARY);
        vhist_ = MakeButton(hwnd, ID_VHIST, L"История", BTN_NORMAL);
        hinfo_ = MakeLabel(hwnd, L"", col::muted);
        hclear_ = MakeButton(hwnd, ID_HCLEAR, L"Очистить историю", BTN_NORMAL);
        ShowWindow(hclear_, SW_HIDE);

        list_ = MakeList(hwnd, ID_LIST,
                         {{L"Биржа", 80, false},
                          {L"Монета", 110, false},
                          {L"Фандинг", 90, true},
                          {L"Каждые", 70, true},
                          {L"В день", 80, true},
                          {L"Годовых", 90, true},
                          {L"Объём 24ч, $", 110, true},
                          {L"Спот есть?", 90, false},
                          {L"До выплаты", 110, true}},
                         &model_);
        model_.sortCol = 2;
        hlist_ = MakeList(hwnd, ID_HLIST,
                          {{L"Биржа", 80, false},
                           {L"Монета", 100, false},
                           {L"Макс. фандинг", 110, true},
                           {L"Последний", 90, true},
                           {L"Каждые", 70, true},
                           {L"В день (макс.)", 110, true},
                           {L"Спот есть?", 86, false},
                           {L"Начало", 110, true},
                           {L"Держался", 104, true},
                           {L"Когда ушёл", 120, true}},
                          &histModel_);
        histModel_.sortCol = 7;
        ShowWindow(hlist_, SW_HIDE);

        cap2_ = MakeLabel(hwnd, L"Позиции симуляции", col::text, g_fontBold);
        pos_ = MakeList(hwnd, ID_POS,
                        {{L"Биржа", 75, false},
                         {L"Монета", 100, false},
                         {L"Вход", 80, true},
                         {L"Сейчас", 80, true},
                         {L"Открыта", 100, true},
                         {L"Выплат", 65, true},
                         {L"Доход, $", 90, true}},
                        &posModel_);
        clist_ = MakeList(hwnd, ID_CLIST,
                          {{L"Биржа", 70, false},
                           {L"Монета", 90, false},
                           {L"Вход", 80, true},
                           {L"Выход", 80, true},
                           {L"Открыта", 100, true},
                           {L"Длилась", 90, true},
                           {L"Выплат", 60, true},
                           {L"Доход, $", 80, true}},
                          &closedModel_);
        closedModel_.sortCol = 4;
        ShowWindow(clist_, SW_HIDE);
        cap3_ = MakeLabel(hwnd, L"Журнал", col::text, g_fontBold);
        log_ = MakeMemo(hwnd, ID_LOG);

        lblChart_ = MakeLabel(hwnd, L"График:", col::muted);
        tf_ = MakeCombo(hwnd, ID_TF);
        for (const wchar_t* s : {L"5 минут", L"15 минут", L"1 час"}) SendMessageW(tf_, CB_ADDSTRING, 0, (LPARAM)s);
        SendMessageW(tf_, CB_SETCURSEL, 2, 0);
        light_ = MakeToggle(hwnd, ID_LIGHT, L"Светлый фон", false);
        cstat_ = MakeLabel(hwnd, L"", col::muted);
        chart_ = MakePairChart(hwnd, ID_CHART);
        status_ = MakeLabel(hwnd, L"Нажми «Запустить». Ключи API не нужны.", col::muted);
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
        f.Add(l1_);
        f.Add(entry_, S(64));
        f.Add(l2_);
        f.Add(exit_, S(64));
        f.Add(l3_, -1, S(14));
        f.NewLine();
        f.Add(l4_);
        f.Add(vol_, S(110), S(14));
        f.Add(l5_);
        f.Add(maxPos_, S(50), S(14));
        f.Add(l6_);
        f.Add(size_, S(70), S(14));
        f.Add(l7_);
        f.Add(int_, S(52));
        f.Add(l8_);

        int y = f.Bottom() + S(10);
        int segH = S(30), segW = S(150), clearW = S(170);
        MoveWindow(vnow_, pad, y, segW, segH, TRUE);
        MoveWindow(vhist_, pad + segW + S(4), y, segW, segH, TRUE);
        int ix = pad + 2 * segW + S(18);
        MoveWindow(hinfo_, ix, y + S(6), std::max(S(50), w - pad - clearW - S(12) - ix), S(20), TRUE);
        MoveWindow(hclear_, w - pad - clearW, y, clearW, segH, TRUE);
        y += segH + S(6);

        int statusH = S(24);
        int bottom = h - statusH - S(12);
        int capH = S(26);
        int avail = std::max(S(360), bottom - y);
        int listH = avail * 34 / 100;
        MoveWindow(list_, pad, y, w - 2 * pad, listH, TRUE);
        MoveWindow(hlist_, pad, y, w - 2 * pad, listH, TRUE);
        y += listH + S(8);
        int lowH = bottom - y;
        int leftW = (w - 2 * pad) * 42 / 100;
        int posH = std::max(S(60), (lowH - 2 * capH - S(6)) / 2);
        MoveWindow(cap2_, pad, y, leftW, capH, TRUE);
        MoveWindow(pos_, pad, y + capH, leftW, posH, TRUE);
        MoveWindow(clist_, pad, y + capH, leftW, posH, TRUE);
        int ly = y + capH + posH + S(6);
        MoveWindow(cap3_, pad, ly, leftW, capH, TRUE);
        MoveWindow(log_, pad, ly + capH, leftW, std::max(S(40), bottom - ly - capH), TRUE);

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
                SetText(status_, L"Остановлено. Позиции симуляции сохранены — можно продолжить.");
                if (histMode_) RefreshHistory();
            } else {
                Apply();
                eng_.Start(hwnd);
                std::wstring line = FmtTime(NowMs() / 1000.0) +
                                    Fmt(L"  Старт: ищу монеты с фандингом от %.3f%%, выход ниже %.3f%%.\r\n",
                                        GetNum(entry_, 0.1), GetNum(exit_, 0.02));
                int len = GetWindowTextLengthW(log_);
                SendMessageW(log_, EM_SETSEL, len, len);
                SendMessageW(log_, EM_REPLACESEL, FALSE, (LPARAM)line.c_str());
                SetText(start_, L"■  Остановить");
                SetButtonKind(start_, BTN_DANGER);
                SetText(status_, L"Загружаю ставки фандинга…");
            }
            RefreshNav();
            return;
        }
        if (id == ID_RESET && code == BN_CLICKED) {
            eng_.Reset();
            OnApp(WM_APP_FUNDING, 0, 0);
            return;
        }
        if ((id == ID_VNOW || id == ID_VHIST) && code == BN_CLICKED) {
            SetMode(id == ID_VHIST);
            return;
        }
        if (id == ID_HCLEAR && code == BN_CLICKED) {
            if (!AskClearHistory(hwnd, L"Фандинг-бот")) return;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.ClearHistory();
            }
            SaveHistory(true);
            RefreshHistory();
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
        if (id >= ID_EX0 && id <= ID_INT && (code == BN_CLICKED || code == EN_CHANGE)) Apply();
    }

    void OnSelect(int listId) override {
        ListModel* m = listId == ID_LIST ? &model_ : listId == ID_HLIST ? &histModel_
                     : listId == ID_POS  ? &posModel_ : listId == ID_CLIST ? &closedModel_ : nullptr;
        if (!m) return;
        selItem_ = ItemOfRow(m->selectedKey);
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
        if (msg != WM_APP_FUNDING) return;
        std::wstring st, errs, logAdd;
        long long now = NowMs();
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            model_.rows.clear();
            for (const auto& o : eng_.opps) {
                ListRow r;
                r.key = ItemKey(o.ex, o.base);
                double perDay = o.rate * 24.0 / o.intervalH;
                double left = o.nextMs > 0 ? (o.nextMs - now) / 1000.0 : NAN;
                r.cells = {ExName(o.ex),
                           W(o.base),
                           Fmt(L"%.4f%%", o.rate),
                           Fmt(L"%.0f ч", o.intervalH),
                           Fmt(L"%.3f%%", perDay),
                           Fmt(L"%.1f%%", perDay * 365),
                           FmtVol(o.vol),
                           o.hasSpot ? L"да" : L"нет",
                           std::isnan(left) ? L"—" : FmtDuration(left)};
                r.sort = {NAN, NAN, o.rate, o.intervalH, perDay, perDay * 365, o.vol, NAN, left};
                r.cellColor[2] = o.rate > 0.5 ? col::red : o.rate > 0.3 ? col::yellow : col::green;
                if (!o.hasSpot) r.color = col::muted;
                model_.rows.push_back(std::move(r));
            }
            posModel_.rows.clear();
            for (const auto& p : eng_.positions) {
                ListRow r;
                r.key = ItemKey(p.ex, p.base);
                r.cells = {ExName(p.ex),
                           W(p.base),
                           Fmt(L"%.4f%%", p.entryRate),
                           Fmt(L"%.4f%%", p.curRate),
                           FmtDuration(now / 1000.0 - p.openedAt),
                           Fmt(L"%d", p.payouts),
                           Fmt(L"%+.4f", p.income)};
                r.sort = {NAN, NAN, p.entryRate, p.curRate, now / 1000.0 - p.openedAt, (double)p.payouts, p.income};
                r.cellColor[6] = p.income >= 0 ? col::green : col::red;
                posModel_.rows.push_back(std::move(r));
            }
            for (auto& l : eng_.newLog) logAdd += l + L"\r\n";
            eng_.newLog.clear();
            st = eng_.status;
            errs = eng_.errors;
        }
        ListApply(list_);
        ListApply(pos_);
        if (histMode_) RefreshHistory();
        UpdateCounts();
        if (!logAdd.empty()) {
            int len = GetWindowTextLengthW(log_);
            if (len > 60000) {
                SetWindowTextW(log_, L"");
                len = 0;
            }
            SendMessageW(log_, EM_SETSEL, len, len);
            SendMessageW(log_, EM_REPLACESEL, FALSE, (LPARAM)logAdd.c_str());
        }
        if (!st.empty()) {
            if (!errs.empty()) {
                SetText(status_, st + L"  ·  Проблемы: " + errs);
                SetLabelColor(status_, col::yellow);
            } else {
                SetText(status_, st);
                SetLabelColor(status_, col::muted);
            }
        }
        double nowSec = now / 1000.0;
        if (nowSec - lastHistSave_ >= 60) SaveHistory();
        if (!selItem_.empty() && !loader_.busy && nowSec - lastRequest_ >= 60) RequestChart();
        UpdateChart();
    }

    bool IsRunning() override { return eng_.Running(); }
    void Stop() override { eng_.Stop(); }

    void Save() override {
        const wchar_t* sec = L"funding";
        for (int e = 0; e < EX_COUNT; ++e) IniSaveToggle(sec, (std::wstring(L"ex") + ExName(e)).c_str(), ex_[e]);
        IniSaveEdit(sec, L"entry", entry_);
        IniSaveEdit(sec, L"exit", exit_);
        IniSaveEdit(sec, L"minVolume", vol_);
        IniSaveEdit(sec, L"maxPositions", maxPos_);
        IniSaveEdit(sec, L"size", size_);
        IniSaveEdit(sec, L"interval", int_);
        IniPut(sec, L"chartTf", Fmt(L"%d", (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0)));
        IniSaveToggle(sec, L"chartLight", light_);
        IniPut(sec, L"view", histMode_ ? L"history" : L"now");
        SaveHistory(true);
    }
    void Load() override {
        const wchar_t* sec = L"funding";
        for (int e = 0; e < EX_COUNT; ++e) IniLoadToggle(sec, (std::wstring(L"ex") + ExName(e)).c_str(), ex_[e]);
        IniLoadEdit(sec, L"entry", entry_);
        IniLoadEdit(sec, L"exit", exit_);
        IniLoadEdit(sec, L"minVolume", vol_);
        IniLoadEdit(sec, L"maxPositions", maxPos_);
        IniLoadEdit(sec, L"size", size_);
        IniLoadEdit(sec, L"interval", int_);
        int t = _wtoi(IniGet(sec, L"chartTf", L"2").c_str());
        if (t >= 0 && t < 3) SendMessageW(tf_, CB_SETCURSEL, t, 0);
        IniLoadToggle(sec, L"chartLight", light_);
        Apply();
        LoadHistory();
        SetMode(IniGet(sec, L"view", L"now") == L"history");
    }

private:
    Engine eng_;
    ListModel model_, posModel_, histModel_, closedModel_;
    bool histMode_ = false;
    double lastHistSave_ = 0;
    HWND title_, hint_, start_, reset_, lblEx_, ex_[EX_COUNT];
    HWND l1_, entry_, l2_, exit_, l3_, l4_, vol_, l5_, maxPos_, l6_, size_, l7_, int_, l8_;
    HWND vnow_, vhist_, hinfo_, hclear_;
    HWND list_, hlist_, cap2_, pos_, clist_, cap3_, log_, status_;
    HWND lblChart_, tf_, light_, cstat_, chart_;

    // график выбранной монеты
    std::string selItem_;  // "биржа|монета"
    BgLoader<ChartLoad> loader_;
    ChartLoad shown_;
    double loadedAt_ = 0, lastRequest_ = 0;

    int Tf() {
        int i = (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0);
        return kTf[(i >= 0 && i < 3) ? i : 2];
    }

    void SetMode(bool hist) {
        histMode_ = hist;
        SetSegment(vnow_, vhist_, hist);
        ShowWindow(list_, hist ? SW_HIDE : SW_SHOW);
        ShowWindow(hlist_, hist ? SW_SHOW : SW_HIDE);
        ShowWindow(pos_, hist ? SW_HIDE : SW_SHOW);
        ShowWindow(clist_, hist ? SW_SHOW : SW_HIDE);
        ShowWindow(hclear_, hist ? SW_SHOW : SW_HIDE);
        SetText(cap2_, hist ? L"Закрытые сделки симуляции" : L"Позиции симуляции");
        if (hist) RefreshHistory();
        UpdateCounts();
    }

    void UpdateCounts() {
        size_t nh, nc;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            nh = eng_.history.size();
            nc = eng_.closed.size();
        }
        SetText(vnow_, Fmt(L"Сейчас · %d", (int)model_.rows.size()));
        SetText(vhist_, Fmt(L"История · %d", (int)nh));
        SetText(hinfo_, histMode_ ? Fmt(L"Монеты, у которых фандинг был выше порога, и сделки бота (%d). "
                                        L"Нажми строку — график.",
                                        (int)nc)
                                  : std::wstring(L"Монеты с фандингом выше порога входа прямо сейчас. "
                                                 L"Нажми строку — график цены и фандинга."));
    }

    void RefreshHistory() {
        double now = NowMs() / 1000.0;
        histModel_.rows.clear();
        closedModel_.rows.clear();
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            for (const auto& e : eng_.history) {
                ListRow r;
                r.key = RowKey(ItemKey(e.ex, e.base), e.start);
                double perDay = e.maxRate * 24.0 / (e.intervalH > 0 ? e.intervalH : 8);
                r.cells = {ExName(e.ex),
                           W(e.base),
                           Fmt(L"%.4f%%", e.maxRate),
                           Fmt(L"%.4f%%", e.lastRate),
                           Fmt(L"%.0f ч", e.intervalH),
                           Fmt(L"%.3f%%", perDay),
                           e.hasSpot ? L"да" : L"нет",
                           FmtTime(e.start, true),
                           FmtDuration(e.end - e.start),
                           AgoText(e.active, e.end, now)};
                r.sort = {NAN, NAN, e.maxRate, e.lastRate, e.intervalH, perDay, NAN, e.start, e.end - e.start,
                          e.active ? -1.0 : now - e.end};
                r.cellColor[2] = e.maxRate > 0.5 ? col::red : e.maxRate > 0.3 ? col::yellow : col::green;
                r.cellColor[9] = e.active ? col::green : col::muted;
                if (!e.hasSpot) r.color = col::muted;
                histModel_.rows.push_back(std::move(r));
            }
            for (const auto& c : eng_.closed) {
                ListRow r;
                r.key = RowKey(ItemKey(c.ex, c.base), c.openedAt);
                r.cells = {ExName(c.ex),
                           W(c.base),
                           Fmt(L"%.4f%%", c.entryRate),
                           Fmt(L"%.4f%%", c.exitRate),
                           FmtTime(c.openedAt, true),
                           FmtDuration(c.closedAt - c.openedAt),
                           Fmt(L"%d", c.payouts),
                           Fmt(L"%+.4f", c.income)};
                r.sort = {NAN, NAN, c.entryRate, c.exitRate, c.openedAt, c.closedAt - c.openedAt, (double)c.payouts,
                          c.income};
                r.cellColor[7] = c.income >= 0 ? col::green : col::red;
                closedModel_.rows.push_back(std::move(r));
            }
        }
        ListApply(hlist_);
        ListApply(clist_);
    }

    void SaveHistory(bool force = false) {
        lastHistSave_ = NowMs() / 1000.0;
        std::vector<std::string> h, c;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            if (!eng_.histDirty && !force) return;
            eng_.histDirty = false;
            char buf[256];
            for (const auto& e : eng_.history) {
                snprintf(buf, sizeof buf, "%.0f,%.0f,%d,%s,%.6f,%.6f,%g,%d", e.start, e.end, e.ex, e.base.c_str(),
                         e.maxRate, e.lastRate, e.intervalH, e.hasSpot ? 1 : 0);
                h.push_back(buf);
            }
            for (const auto& x : eng_.closed) {
                snprintf(buf, sizeof buf, "%.0f,%.0f,%d,%s,%.6f,%.6f,%d,%.6f", x.openedAt, x.closedAt, x.ex,
                         x.base.c_str(), x.entryRate, x.exitRate, x.payouts, x.income);
                c.push_back(buf);
            }
        }
        WriteCsvRows(HistoryFile(L"funding.csv"), kHistHeader, h);
        WriteCsvRows(HistoryFile(L"funding_trades.csv"), kClosedHeader, c);
    }

    void LoadHistory() {
        std::vector<std::vector<std::string>> rows, trades;
        ReadCsvRows(HistoryFile(L"funding.csv"), rows);
        ReadCsvRows(HistoryFile(L"funding_trades.csv"), trades);
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.ClearHistory();
        for (auto& c : rows) {
            if (c.size() < 8) continue;
            Episode e;
            e.start = atof(c[0].c_str());
            e.end = atof(c[1].c_str());
            e.ex = atoi(c[2].c_str());
            e.base = c[3];
            if (e.start <= 0 || e.ex < 0 || e.ex >= EX_COUNT || e.base.empty()) continue;
            e.maxRate = atof(c[4].c_str());
            e.lastRate = atof(c[5].c_str());
            e.intervalH = atof(c[6].c_str());
            e.hasSpot = c[7] == "1";
            eng_.AddEpisode(e);
        }
        for (auto& c : trades) {
            if (c.size() < 8) continue;
            Closed x;
            x.openedAt = atof(c[0].c_str());
            x.closedAt = atof(c[1].c_str());
            x.ex = atoi(c[2].c_str());
            x.base = c[3];
            if (x.openedAt <= 0 || x.ex < 0 || x.ex >= EX_COUNT || x.base.empty()) continue;
            x.entryRate = atof(c[4].c_str());
            x.exitRate = atof(c[5].c_str());
            x.payouts = atoi(c[6].c_str());
            x.income = atof(c[7].c_str());
            eng_.AddClosed(x);
        }
        eng_.histDirty = false;
    }

    void RequestChart() {
        int ex;
        std::string base;
        if (!ParseItem(selItem_, ex, base)) return;
        std::string key = selItem_;
        int tf = Tf();
        lastRequest_ = NowMs() / 1000.0;
        loader_.Start(hwnd, WM_APP_CANDLES, [ex, base, key, tf](ChartLoad& r) {
            r.key = key;
            r.tf = tf;
            std::thread other([&] { FetchFundingHistory(ex, base, r.points, r.errF); });
            FetchCandles(ex, false, base, tf, 600, r.candles, r.errC);
            other.join();
        });
    }

    void UpdateChart() {
        PairChartData d;
        d.light = IsOn(light_);
        d.tfMin = Tf();
        d.viewKey = selItem_ + "|" + std::to_string(d.tfMin);
        d.lowerName = L"Фандинг";
        d.liveLabel = L"сейчас ";
        d.lastLabel.clear();
        d.labelDec = 4;
        int ex;
        std::string base;
        std::wstring cs;
        if (!ParseItem(selItem_, ex, base)) {
            d.message = L"Выбери монету в таблице — здесь появится график цены и фандинга";
        } else {
            d.coin = W(base);
            d.candleLeg = std::wstring(ExName(ex)) + L" фьюч";
            Live lv;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                auto it = eng_.live.find(selItem_);
                if (it != eng_.live.end()) lv = it->second;
            }
            d.liveSpread = lv.rate;
            d.spreadTitle = d.candleLeg + Fmt(L"  ·  выплата каждые %g ч", lv.intervalH);
            if (!std::isnan(lv.rate)) {
                d.note = Fmt(L"в день %.3f%%", lv.rate * 24.0 / (lv.intervalH > 0 ? lv.intervalH : 8));
                if (lv.nextMs > 0) d.note += L"   до выплаты " + FmtDuration((lv.nextMs - NowMs()) / 1000.0);
            } else {
                d.note = eng_.Running() ? L"текущая ставка появится после обновления"
                                        : L"бот остановлен — текущей ставки нет, нажми «Запустить»";
            }
            if (shown_.key != selItem_ || shown_.tf != d.tfMin) {
                d.message = L"Загружаю свечи и историю фандинга…";
                cs = L"загрузка…";
            } else if (shown_.candles.empty()) {
                d.message = L"Не удалось загрузить свечи " + d.candleLeg + L": " + W(shown_.errC);
            } else {
                d.candles = shown_.candles;
                // ставка периода, в который попадает свеча: первая выплата после начала свечи
                const auto& pts = shown_.points;
                double ivl = lv.intervalH * 3600;
                if (pts.size() >= 2 && pts.back().t - pts[pts.size() - 2].t > 0) ivl = pts.back().t - pts[pts.size() - 2].t;
                d.spread.assign(d.candles.size(), NAN);
                for (size_t i = 0; i < d.candles.size(); ++i) {
                    double t = d.candles[i].t;
                    auto it = std::upper_bound(pts.begin(), pts.end(), t,
                                               [](double v, const FundingPoint& p) { return v < p.t; });
                    if (it != pts.end()) {
                        if (it->t - t <= ivl * 1.5 + d.tfMin * 60) d.spread[i] = it->rate * 100.0;
                    } else if (!std::isnan(lv.rate)) {
                        d.spread[i] = lv.rate;  // текущий период — ставка ещё не выплачена
                    }
                }
                if (pts.empty()) d.note += L"   история фандинга недоступна: " + W(shown_.errF);
                cs = Fmt(L"свечей: %d  ·  выплат: %d  ·  обновлено в %ls", (int)d.candles.size(), (int)pts.size(),
                         FmtTime(loadedAt_).c_str());
                if (loader_.busy) cs += L"  ·  обновляю…";
            }
        }
        SetText(cstat_, cs);
        PairChartSet(chart_, d);
    }

    void Apply() {
        Settings s;
        for (int e = 0; e < EX_COUNT; ++e) s.ex[e] = IsOn(ex_[e]);
        s.entry = GetNum(entry_, 0.1);
        s.exit = GetNum(exit_, 0.02);
        s.minVol = GetNum(vol_, 1000000);
        s.maxPos = std::max(1, (int)GetNum(maxPos_, 3));
        s.size = GetNum(size_, 20);
        s.interval = std::max(3, (int)GetNum(int_, 10));
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.settings = s;
    }
};

}  // namespace

Page* CreateFundingPage() { return new FundingPage(); }
