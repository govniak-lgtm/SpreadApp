// Раздел «Арбитраж»: объединяет app.py, all_coins_scanner.py, clean_arbitrage.py, script.py,
// triple_exchange_arbitrage*.py, futures_arbitrage.py, arbitrage_bot.py, cross_exchange_scanner.py, spread_live.py.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#include "arb_common.h"
#include "history.h"
#include "net.h"
#include "pages.h"
#include "pairchart.h"

#include <shellapi.h>

namespace {

struct Settings {
    bool ex[EX_COUNT] = {true, true, true, true, true, true, true, true};
    bool kind[K_COUNT] = {true, true, true, false};
    double minSpread = 3, maxSpread = 20, minVol = 10000, fee = 0.3;
    int interval = 3;
    bool csv = false;
};

struct Opp {
    std::string key, base;
    int kind = 0;
    Leg buy, sell;
    double buyPrice = 0, sellPrice = 0, spread = 0, net = 0, vol = 0, since = 0;
};

// Спред по стакану (лучший bid продажи против лучшего ask покупки), последнее значение за каждую минуту.
// Биржи не отдают историю стакана, поэтому программа записывает её сама, пока работает сканер.
struct BookPoint {
    long long minute;  // начало минуты, unix сек
    double spread;     // %
};
const size_t kBookKeep = 3 * 24 * 60;  // храним 3 суток

struct Track {
    std::string base;
    int kind = 0;
    Leg buy, sell;
    std::deque<BookPoint> book;
    double live = NAN;  // спред по стакану на последнем скане, %
    double buyPrice = 0, sellPrice = 0;
    double lastInFilter = 0, since = 0;
    bool inFilter = false;
};

// Эпизод истории: связка проходила фильтр с start по end (перерывы короче kMergeSec склеиваются).
struct Episode {
    std::string key, base;
    int kind = 0;
    Leg buy, sell;
    double start = 0, end = 0, maxSpread = 0, lastSpread = 0;
    bool active = false;
};
const double kMergeSec = 300;
const size_t kHistMax = 5000;

class Engine {
public:
    std::mutex mx;
    Settings settings;               // под mx
    std::vector<Opp> opps;           // под mx
    std::map<std::string, Track> tracks;  // под mx
    std::wstring status, errors;     // под mx
    double lastScan = 0;
    // история (под mx)
    std::deque<Episode> history;     // по времени начала
    bool histDirty = false;
    std::string watchKey;            // выбранная связка: её цены пишутся, даже когда она вне фильтра
    // текущий спред по стакану для каждой связки из истории (NAN — нет цен: биржа не ответила или выключена)
    std::unordered_map<std::string, double> current;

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
        current.clear();  // сканер остановлен — текущих цен нет
    }

    // под mx
    void AddEpisode(const Episode& e) {
        history.push_back(e);
        lastEp_[e.key] = histFirst_ + (long long)history.size() - 1;
        while (history.size() > kHistMax) {
            auto it = lastEp_.find(history.front().key);
            if (it != lastEp_.end() && it->second == histFirst_) lastEp_.erase(it);
            history.pop_front();
            ++histFirst_;
        }
        histDirty = true;
    }
    void ClearHistory() {
        history.clear();
        lastEp_.clear();
        histFirst_ = 0;
        histDirty = true;
    }

private:
    std::atomic<bool> running_{false};
    std::atomic<int> gen_{0};
    HWND notify_ = nullptr;
    long long histFirst_ = 0;                            // номер history.front()
    std::unordered_map<std::string, long long> lastEp_;  // связка → номер её последнего эпизода

    void Loop(int gen) {
        while (gen_ == gen) {
            ScanOnce(gen);
            int interval;
            {
                std::lock_guard<std::mutex> lk(mx);
                interval = std::max(1, settings.interval);
            }
            for (int i = 0; i < interval * 10 && gen_ == gen; ++i) Sleep(100);
        }
    }

    void ScanOnce(int gen) {
        Settings s;
        {
            std::lock_guard<std::mutex> lk(mx);
            s = settings;
        }
        bool needSpot = s.kind[K_SAME_SF] || s.kind[K_CROSS_SF] || s.kind[K_SS];
        bool needFut = s.kind[K_SAME_SF] || s.kind[K_CROSS_SF] || s.kind[K_FF];
        Snapshot snap;
        FetchSnapshot(s.ex, needSpot, needFut, snap);
        if (gen_ != gen) return;

        double now = NowMs() / 1000.0;
        auto quote = [&](Leg l, const std::string& base) { return snap.Find(l, base); };

        std::vector<Opp> found;
        auto consider = [&](int kind, Leg b, Leg sl, const std::string& base) {
            const Quote* qb = quote(b, base);
            const Quote* qs = quote(sl, base);
            if (!qb || !qs || qb->ask <= 0 || qs->bid <= 0) return;
            double spread = (qs->bid - qb->ask) / qb->ask * 100.0;
            if (spread < s.minSpread || spread > s.maxSpread) return;
            double vol = std::min(qb->vol, qs->vol);
            if (vol < s.minVol) return;
            Opp o;
            o.key = MakeKey(kind, b, sl, base);
            o.base = base;
            o.kind = kind;
            o.buy = b;
            o.sell = sl;
            o.buyPrice = qb->ask;
            o.sellPrice = qs->bid;
            o.spread = spread;
            o.net = spread - s.fee;
            o.vol = vol;
            found.push_back(o);
        };

        ForEachPair(snap, s.ex, s.kind, consider);
        std::sort(found.begin(), found.end(), [](const Opp& x, const Opp& y) { return x.spread > y.spread; });
        std::wstring errs = snap.Errors();

        {
            std::lock_guard<std::mutex> lk(mx);
            std::set<std::string> keys;
            for (auto& o : found) {
                Track& t = tracks[o.key];
                if (t.base.empty()) {
                    t.base = o.base;
                    t.kind = o.kind;
                    t.buy = o.buy;
                    t.sell = o.sell;
                }
                if (!t.inFilter) {
                    t.inFilter = true;
                    t.since = now;
                }
                t.lastInFilter = now;
                o.since = t.since;
                keys.insert(o.key);

                // история: продлеваем эпизод, если связка вернулась быстрее чем за kMergeSec, иначе начинаем новый
                Episode* ep = nullptr;
                auto it = lastEp_.find(o.key);
                if (it != lastEp_.end() && it->second >= histFirst_) {
                    Episode& e = history[(size_t)(it->second - histFirst_)];
                    if (e.active || now - e.end <= kMergeSec) ep = &e;
                }
                if (!ep) {
                    Episode e;
                    e.key = o.key;
                    e.base = o.base;
                    e.kind = o.kind;
                    e.buy = o.buy;
                    e.sell = o.sell;
                    e.start = now;
                    e.maxSpread = o.spread;
                    AddEpisode(e);
                    ep = &history.back();
                }
                ep->active = true;
                ep->end = now;
                ep->lastSpread = o.spread;
                ep->maxSpread = std::max(ep->maxSpread, o.spread);
            }
            for (auto& e : history)
                if (e.active && !keys.count(e.key)) e.active = false;
            if (!found.empty()) histDirty = true;
            // текущий спред для всех связок из истории — даже тех, что уже не проходят фильтр
            current.clear();
            for (const auto& e : history) {
                if (current.count(e.key)) continue;
                const Quote* qb = quote(e.buy, e.base);
                const Quote* qs = quote(e.sell, e.base);
                current[e.key] = qb && qs && qb->ask > 0 && qs->bid > 0 ? (qs->bid - qb->ask) / qb->ask * 100.0 : NAN;
            }

            // выбранную в истории связку отслеживаем, даже если она сейчас не проходит фильтр
            if (!watchKey.empty() && !tracks.count(watchKey)) {
                Track t;
                if (ParseKey(watchKey, t.kind, t.buy, t.sell, t.base)) tracks[watchKey] = t;
            }
            for (auto it = tracks.begin(); it != tracks.end();) {
                Track& t = it->second;
                if (!keys.count(it->first)) t.inFilter = false;
                const Quote* qb = quote(t.buy, t.base);
                const Quote* qs = quote(t.sell, t.base);
                if (qb && qs && qb->ask > 0 && qs->bid > 0) {
                    t.buyPrice = qb->ask;
                    t.sellPrice = qs->bid;
                    t.live = (qs->bid - qb->ask) / qb->ask * 100.0;
                    long long m = (long long)std::floor(now / 60) * 60;
                    if (!t.book.empty() && t.book.back().minute == m) t.book.back().spread = t.live;
                    else t.book.push_back({m, t.live});
                    while (t.book.size() > kBookKeep) t.book.pop_front();
                }
                // забываем связки, которых нет в фильтре больше 30 минут (кроме выбранной)
                if (!t.inFilter && now - t.lastInFilter > 1800 && it->first != watchKey) it = tracks.erase(it);
                else ++it;
            }
            opps = found;
            errors = errs;
            lastScan = now;
            status = Fmt(L"Обновлено в %ls  ·  найдено связок: %d", FmtTime(now).c_str(), (int)found.size());
        }

        if (s.csv && !found.empty()) {
            std::wstring path = g_exeDir + L"\\arbitrage_log.csv";
            bool fresh = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
            FILE* f = _wfopen(path.c_str(), L"ab");
            if (f) {
                if (fresh) fputs("timestamp,datetime,pair,type,buy_price,sell_price,spread_pct\n", f);
                time_t tt = (time_t)now;
                struct tm tmv {};
                localtime_s(&tmv, &tt);
                char dt[32];
                strftime(dt, sizeof dt, "%Y-%m-%d %H:%M:%S", &tmv);
                for (auto& o : found) {
                    std::string type = U8(LegName(o.buy) + L" > " + LegName(o.sell));
                    fprintf(f, "%.3f,%s,%s/USDT,%s,%.10g,%.10g,%.4f\n", now, dt, o.base.c_str(), type.c_str(),
                            o.buyPrice, o.sellPrice, o.spread);
                }
                fclose(f);
            }
        }
        PostMessageW(notify_, WM_APP_ARB, 0, 0);
    }
};

enum {
    ID_START = 100,
    ID_EX0 = 101,                 // по одной на биржу
    ID_KIND0 = ID_EX0 + EX_COUNT,  // по одной на вид связки
    ID_MIN = ID_KIND0 + K_COUNT,  // поля настроек — сразу после галочек
    ID_MAX,
    ID_VOL,
    ID_FEE,
    ID_INT,
    ID_CSV,
    ID_LOG,
    ID_LIST = 120,
    ID_CHART,
    ID_TF,
    ID_SRC,
    ID_LIGHT,
    ID_HLIST,
    ID_SPR,
    ID_VNOW = 130,
    ID_VHIST,
    ID_HCLEAR,
};

static_assert(ID_LOG < ID_LIST, "номера галочек и полей настроек налезают на таблицу");
const int kTf[] = {1, 5, 15, 60};  // таймфреймы графика, минут
const char* kHistHeader = "start,end,coin,kind,buy,sell,max_spread_pct,last_spread_pct";

class ArbPage : public Page {
public:
    const wchar_t* Name() override { return L"Арбитраж спредов"; }

    void Create() override {
        title_ = MakeLabel(hwnd, L"Арбитраж спредов", col::text, g_fontTitle);
        hint_ = MakeLabel(hwnd,
                          L"Ищет монеты, которые на одном рынке дешевле, чем на другом. Схема: купить там, где дешевле "
                          L"(колонка «Покупка»), и одновременно продать/зашортить там, где дороже («Продажа»). "
                          L"Нажми на строку — снизу появится график цены и спреда этой связки.",
                          col::muted, g_font, 0, true);
        start_ = MakeButton(hwnd, ID_START, L"▶  Запустить", BTN_PRIMARY);

        lblEx_ = MakeLabel(hwnd, L"Биржи:", col::muted);
        for (int e = 0; e < EX_COUNT; ++e) ex_[e] = MakeToggle(hwnd, ID_EX0 + e, ExName(e), true);
        lblKind_ = MakeLabel(hwnd, L"Связки:", col::muted);
        kind_[K_SAME_SF] = MakeToggle(hwnd, ID_KIND0 + 0, L"Спот→Фьюч (1 биржа)", true);
        kind_[K_CROSS_SF] = MakeToggle(hwnd, ID_KIND0 + 1, L"Спот→Фьюч (2 биржи)", true);
        kind_[K_FF] = MakeToggle(hwnd, ID_KIND0 + 2, L"Фьюч↔Фьюч", true);
        kind_[K_SS] = MakeToggle(hwnd, ID_KIND0 + 3, L"Спот↔Спот (с переводом)", false);

        l1_ = MakeLabel(hwnd, L"Спред от", col::muted);
        min_ = MakeEdit(hwnd, ID_MIN, L"3");
        l2_ = MakeLabel(hwnd, L"% до", col::muted);
        max_ = MakeEdit(hwnd, ID_MAX, L"20");
        l3_ = MakeLabel(hwnd, L"%", col::muted);
        l4_ = MakeLabel(hwnd, L"Объём 24ч от $", col::muted);
        vol_ = MakeEdit(hwnd, ID_VOL, L"10000");
        l5_ = MakeLabel(hwnd, L"Комиссии, %", col::muted);
        fee_ = MakeEdit(hwnd, ID_FEE, L"0.3");
        l6_ = MakeLabel(hwnd, L"Каждые", col::muted);
        int_ = MakeEdit(hwnd, ID_INT, L"3");
        l7_ = MakeLabel(hwnd, L"сек", col::muted);
        csv_ = MakeToggle(hwnd, ID_CSV, L"Писать в CSV", false);
        log_ = MakeButton(hwnd, ID_LOG, L"Открыть лог", BTN_NORMAL);

        vnow_ = MakeButton(hwnd, ID_VNOW, L"Сейчас", BTN_PRIMARY);
        vhist_ = MakeButton(hwnd, ID_VHIST, L"История", BTN_NORMAL);
        hinfo_ = MakeLabel(hwnd, L"", col::muted);
        hclear_ = MakeButton(hwnd, ID_HCLEAR, L"Очистить историю", BTN_NORMAL);
        ShowWindow(hclear_, SW_HIDE);

        list_ = MakeList(hwnd, ID_LIST,
                         {{L"Монета", 100, false},
                          {L"Спред", 92, true},
                          {L"Чистыми", 92, true},
                          {L"Тип связки", 168, false},
                          {L"Покупка", 144, false},
                          {L"Цена", 100, true},
                          {L"Продажа", 144, false},
                          {L"Цена", 100, true},
                          {L"Объём 24ч, $", 120, true},
                          {L"Держится", 100, true}},
                         &model_);
        model_.sortCol = 1;
        hlist_ = MakeList(hwnd, ID_HLIST,
                          {{L"Монета", 84, false},
                           {L"Максимум", 96, true},
                           {L"Последний", 104, true},
                           {L"Сейчас", 86, true},
                           {L"Тип связки", 140, false},
                           {L"Покупка", 130, false},
                           {L"Продажа", 130, false},
                           {L"Начало", 100, true},
                           {L"Держалась", 100, true},
                           {L"Когда ушла", 120, true}},
                          &histModel_);
        histModel_.sortCol = 7;  // новые сверху
        ShowWindow(hlist_, SW_HIDE);

        lblChart_ = MakeLabel(hwnd, L"График:", col::muted);
        tf_ = MakeCombo(hwnd, ID_TF);
        for (const wchar_t* s : {L"1 минута", L"5 минут", L"15 минут", L"1 час"})
            SendMessageW(tf_, CB_ADDSTRING, 0, (LPARAM)s);
        SendMessageW(tf_, CB_SETCURSEL, 0, 0);
        lblSrc_ = MakeLabel(hwnd, L"Свечи сверху:", col::muted);
        src_ = MakeCombo(hwnd, ID_SRC);
        SendMessageW(src_, CB_ADDSTRING, 0, (LPARAM)L"где покупаем");
        SendMessageW(src_, CB_ADDSTRING, 0, (LPARAM)L"где продаём");
        SendMessageW(src_, CB_SETCURSEL, 0, 0);
        lblSpr_ = MakeLabel(hwnd, L"Спред по:", col::muted);
        spr_ = MakeCombo(hwnd, ID_SPR);
        SendMessageW(spr_, CB_ADDSTRING, 0, (LPARAM)L"стакану (bid/ask)");
        SendMessageW(spr_, CB_ADDSTRING, 0, (LPARAM)L"закрытию свечей");
        SendMessageW(spr_, CB_SETCURSEL, 0, 0);
        light_ = MakeToggle(hwnd, ID_LIGHT, L"Светлый фон", false);
        cstat_ = MakeLabel(hwnd, L"", col::muted);
        chart_ = MakePairChart(hwnd, ID_CHART);
        status_ =MakeLabel(hwnd, L"Нажми «Запустить», чтобы начать поиск. Ключи API не нужны — используются публичные цены.",
                            col::muted);
        UpdateDetails();
    }

    void Layout(int w, int h) override {
        int pad = S(20);
        int bw = S(150);
        MoveWindow(title_, pad, S(14), w - 2 * pad - bw, S(36), TRUE);
        MoveWindow(start_, w - pad - bw, S(14), bw, S(38), TRUE);
        MoveWindow(hint_, pad, S(54), w - 2 * pad, S(40), TRUE);

        Flow f(pad, S(100), w - pad);
        f.Add(lblEx_);
        for (int e = 0; e < EX_COUNT; ++e) f.Add(ex_[e], -1, e == EX_COUNT - 1 ? S(18) : 0);
        f.KeepTogether({lblKind_, kind_[0], kind_[1], kind_[2], kind_[3]});  // «Связки» не разрываем
        f.Add(lblKind_);
        for (int k = 0; k < K_COUNT; ++k) f.Add(kind_[k]);
        f.NewLine();
        f.Add(l1_);
        f.Add(min_, S(64));
        f.Add(l2_);
        f.Add(max_, S(64));
        f.Add(l3_, -1, S(14));
        f.Add(l4_);
        f.Add(vol_, S(100), S(14));
        f.Add(l5_);
        f.Add(fee_, S(64), S(14));
        f.Add(l6_);
        f.Add(int_, S(52));
        f.Add(l7_, -1, S(14));
        f.Add(csv_);
        f.Add(log_);

        int y = f.Bottom() + S(12);
        int segH = S(30), segW = S(150), clearW = S(170);
        MoveWindow(vnow_, pad, y, segW, segH, TRUE);
        MoveWindow(vhist_, pad + segW + S(4), y, segW, segH, TRUE);
        int ix = pad + 2 * segW + S(18);
        MoveWindow(hinfo_, ix, y + S(6), std::max(S(50), w - pad - clearW - S(12) - ix), S(20), TRUE);
        MoveWindow(hclear_, w - pad - clearW, y, clearW, segH, TRUE);
        y += segH + S(6);

        int statusH = S(24);
        int bottom = h - statusH - S(12);
        int avail = std::max(S(320), bottom - y);
        int listH = avail * 28 / 100;
        MoveWindow(list_, pad, y, w - 2 * pad, listH, TRUE);
        MoveWindow(hlist_, pad, y, w - 2 * pad, listH, TRUE);
        y += listH + S(8);
        Flow g(pad, y, w - pad);
        g.Add(lblChart_);
        g.Add(tf_, S(120), S(14));
        g.Add(lblSrc_);
        g.Add(src_, S(150), S(14));
        g.Add(lblSpr_);
        g.Add(spr_, S(165), S(14));
        g.Add(light_, -1, S(14));
        g.Add(cstat_, std::max(S(120), w - pad - g.x));
        y = g.Bottom() + S(6);
        MoveWindow(chart_, pad, y, w - 2 * pad, std::max(S(200), bottom - y), TRUE);
        MoveWindow(status_, pad, h - statusH - S(8), w - 2 * pad, statusH, TRUE);
    }

    void OnCommand(int id, int code, HWND) override {
        if (id == ID_START && code == BN_CLICKED) {
            if (eng_.Running()) {
                eng_.Stop();
                SetText(start_, L"▶  Запустить");
                SetButtonKind(start_, BTN_PRIMARY);
                SetText(status_, L"Остановлено.");
                if (histMode_) RefreshHistory();
            } else {
                ApplySettings();
                eng_.Start(hwnd);
                SetText(start_, L"■  Остановить");
                SetButtonKind(start_, BTN_DANGER);
                SetText(status_, L"Загружаю цены с бирж… (первый раз может занять несколько секунд)");
                SetLabelColor(status_, col::muted);
            }
            RefreshNav();
            return;
        }
        if (id == ID_LOG && code == BN_CLICKED) {
            // открываем CSV в программе, которая назначена для таких файлов (обычно Excel)
            std::wstring path = g_exeDir + L"\\arbitrage_log.csv";
            if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                MessageBoxW(GetAncestor(hwnd, GA_ROOT),
                            L"Лог ещё не создан. Включи «Писать в CSV» и запусти сканер — найденные связки будут "
                            L"записываться в arbitrage_log.csv рядом с программой.",
                            L"Лог арбитража", MB_OK | MB_ICONINFORMATION);
            } else if ((INT_PTR)ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL) <= 32) {
                // для CSV не назначена программа — показываем файл в проводнике
                std::wstring arg = L"/select,\"" + path + L"\"";
                ShellExecuteW(hwnd, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            }
            return;
        }
        if ((id == ID_VNOW || id == ID_VHIST) && code == BN_CLICKED) {
            SetMode(id == ID_VHIST);
            return;
        }
        if (id == ID_HCLEAR && code == BN_CLICKED) {
            if (!AskClearHistory(hwnd, L"Арбитраж спредов")) return;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.ClearHistory();
            }
            SaveHistory();
            histModel_.selectedKey.clear();
            RefreshHistory();
            UpdateDetails();
            return;
        }
        if ((id >= ID_EX0 && id <= ID_CSV) && (code == BN_CLICKED || code == EN_CHANGE)) ApplySettings();
        if (id == ID_TF && code == CBN_SELCHANGE) {
            RequestCandles();
            UpdateDetails();
        }
        if (((id == ID_SRC || id == ID_SPR) && code == CBN_SELCHANGE) || (id == ID_LIGHT && code == BN_CLICKED))
            UpdateDetails();
    }

    void OnSelect(int) override {
        Watch();
        RequestCandles();
        UpdateDetails();
    }

    void OnApp(UINT msg, WPARAM wp, LPARAM) override {
        if (msg == WM_APP_CANDLES) {
            if ((int)wp != creq_) return;  // пришёл ответ на старый запрос
            {
                std::lock_guard<std::mutex> lk(cmx_);
                uiBuy_.swap(cBuy_);
                uiSell_.swap(cSell_);
                uiErrBuy_ = cErrBuy_;
                uiErrSell_ = cErrSell_;
            }
            cKey_ = cPendingKey_;
            cTf_ = cPendingTf_;
            cBusy_ = false;
            cLoadedAt_ = NowMs() / 1000.0;
            UpdateDetails();
            return;
        }
        if (msg != WM_APP_ARB) return;
        std::wstring st, errs;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            double now = eng_.lastScan;
            model_.rows.clear();
            for (const auto& o : eng_.opps) {
                ListRow r;
                r.key = o.key;
                r.cells = {W(o.base),
                           Fmt(L"%.2f%%", o.spread),
                           Fmt(L"%.2f%%", o.net),
                           KindName(o.kind, o.buy),
                           BuyAction(o.buy),
                           FmtPrice(o.buyPrice),
                           SellAction(o.sell),
                           FmtPrice(o.sellPrice),
                           FmtVol(o.vol),
                           FmtDuration(now - o.since)};
                r.sort = {NAN, o.spread, o.net, NAN, NAN, o.buyPrice, NAN, o.sellPrice, o.vol, now - o.since};
                r.cellColor[1] = o.spread >= 2 * minSpreadShown_ ? col::green : col::yellow;
                r.cellColor[2] = o.net > 0 ? col::green : col::red;
                r.cellColor[4] = RGB(110, 231, 183);
                r.cellColor[6] = RGB(252, 165, 165);
                model_.rows.push_back(std::move(r));
            }
            st = eng_.status;
            errs = eng_.errors;
        }
        ListApply(list_);
        if (histMode_) RefreshHistory();
        UpdateCounts();
        if (model_.rows.empty())
            st += L"  ·  Сейчас ни одна монета не прошла фильтр — попробуй уменьшить «Спред от» или объём.";
        if (!errs.empty()) {
            SetText(status_, st + L"  ·  Проблемы: " + errs);
            SetLabelColor(status_, col::yellow);
        } else {
            SetText(status_, st);
            SetLabelColor(status_, col::muted);
        }
        double now = NowMs() / 1000.0;
        if (now - lastHistSave_ >= 60) SaveHistory();
        // свечи выбранной связки обновляем раз в несколько секунд
        std::string key = SelPair();
        if (!key.empty() && !cBusy_) {
            int tf = Tf();
            double every = tf <= 1 ? 10 : tf <= 5 ? 20 : tf <= 15 ? 30 : 60;
            if (cKey_ != key || cTf_ != tf || now - cLast_ >= every) RequestCandles();
        }
        UpdateDetails();
    }

    bool IsRunning() override { return eng_.Running(); }
    void Stop() override { eng_.Stop(); }

    void Save() override {
        const wchar_t* sec = L"arbitrage";
        for (int e = 0; e < EX_COUNT; ++e) IniSaveToggle(sec, (std::wstring(L"ex") + ExName(e)).c_str(), ex_[e]);
        for (int k = 0; k < K_COUNT; ++k) IniSaveToggle(sec, Fmt(L"kind%d", k).c_str(), kind_[k]);
        IniSaveEdit(sec, L"minSpread", min_);
        IniSaveEdit(sec, L"maxSpread", max_);
        IniSaveEdit(sec, L"minVolume", vol_);
        IniSaveEdit(sec, L"fee", fee_);
        IniSaveEdit(sec, L"interval", int_);
        IniSaveToggle(sec, L"csv", csv_);
        IniPut(sec, L"chartTf", Fmt(L"%d", (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0)));
        IniPut(sec, L"chartCandles", Fmt(L"%d", (int)SendMessageW(src_, CB_GETCURSEL, 0, 0)));
        IniSaveToggle(sec, L"chartLight", light_);
        IniPut(sec, L"chartSpread", Fmt(L"%d", (int)SendMessageW(spr_, CB_GETCURSEL, 0, 0)));
        IniPut(sec, L"view", histMode_ ? L"history" : L"now");
        SaveHistory(true);
    }
    void Load() override {
        const wchar_t* sec = L"arbitrage";
        int t = _wtoi(IniGet(sec, L"chartTf", L"0").c_str());
        if (t >= 0 && t < 4) SendMessageW(tf_, CB_SETCURSEL, t, 0);
        int s = _wtoi(IniGet(sec, L"chartCandles", L"0").c_str());
        if (s >= 0 && s < 2) SendMessageW(src_, CB_SETCURSEL, s, 0);
        int sp = _wtoi(IniGet(sec, L"chartSpread", L"0").c_str());
        if (sp >= 0 && sp < 2) SendMessageW(spr_, CB_SETCURSEL, sp, 0);
        IniLoadToggle(sec, L"chartLight", light_);
        for (int e = 0; e < EX_COUNT; ++e) IniLoadToggle(sec, (std::wstring(L"ex") + ExName(e)).c_str(), ex_[e]);
        for (int k = 0; k < K_COUNT; ++k) IniLoadToggle(sec, Fmt(L"kind%d", k).c_str(), kind_[k]);
        IniLoadEdit(sec, L"minSpread", min_);
        IniLoadEdit(sec, L"maxSpread", max_);
        IniLoadEdit(sec, L"minVolume", vol_);
        IniLoadEdit(sec, L"fee", fee_);
        IniLoadEdit(sec, L"interval", int_);
        IniLoadToggle(sec, L"csv", csv_);
        ApplySettings();
        LoadHistory();
        SetMode(IniGet(sec, L"view", L"now") == L"history");
    }

private:
    Engine eng_;
    ListModel model_, histModel_;
    double minSpreadShown_ = 3;
    bool histMode_ = false;
    double lastHistSave_ = 0;
    HWND title_, hint_, start_, lblEx_, ex_[EX_COUNT], lblKind_, kind_[K_COUNT];
    HWND l1_, min_, l2_, max_, l3_, l4_, vol_, l5_, fee_, l6_, int_, l7_, csv_, log_;
    HWND vnow_, vhist_, hinfo_, hclear_;
    HWND list_, hlist_, chart_, status_;
    HWND lblChart_, tf_, lblSrc_, src_, lblSpr_, spr_, light_, cstat_;

    // --- свечи для графика (загружаются в фоне)
    std::mutex cmx_;
    std::vector<Candle> cBuy_, cSell_;  // готовый результат потока (под cmx_)
    std::string cErrBuy_, cErrSell_;    // под cmx_
    std::atomic<int> creq_{0};
    std::vector<Candle> uiBuy_, uiSell_;  // копии для окна
    std::string uiErrBuy_, uiErrSell_;
    std::string cKey_, cPendingKey_;
    int cTf_ = 0, cPendingTf_ = 0;
    bool cBusy_ = false;
    double cLast_ = 0, cLoadedAt_ = 0;

    int Tf() {
        int i = (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0);
        return kTf[(i >= 0 && i < 4) ? i : 0];
    }

    // связка, выбранная в текущей таблице («Сейчас» или «История»)
    std::string SelPair() { return histMode_ ? ItemOfRow(histModel_.selectedKey) : model_.selectedKey; }

    void Watch() {
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.watchKey = SelPair();
    }

    void SetMode(bool hist) {
        histMode_ = hist;
        SetSegment(vnow_, vhist_, hist);
        ShowWindow(list_, hist ? SW_HIDE : SW_SHOW);
        ShowWindow(hlist_, hist ? SW_SHOW : SW_HIDE);
        ShowWindow(hclear_, hist ? SW_SHOW : SW_HIDE);
        if (hist) RefreshHistory();
        UpdateCounts();
        Watch();
        RequestCandles();
        UpdateDetails();
    }

    void UpdateCounts() {
        size_t nh;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            nh = eng_.history.size();
        }
        SetText(vnow_, Fmt(L"Сейчас · %d", (int)model_.rows.size()));
        SetText(vhist_, Fmt(L"История · %d", (int)nh));
        SetText(hinfo_, histMode_ ? L"Все связки, которые проходили фильтр, и их спред сейчас. Нажми строку — график."
                                  : L"Связки, которые проходят фильтр прямо сейчас.");
    }

    void RefreshHistory() {
        double now = NowMs() / 1000.0;
        histModel_.rows.clear();
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            histModel_.rows.reserve(eng_.history.size());
            for (const auto& e : eng_.history) {
                auto ci = eng_.current.find(e.key);
                double cur = ci != eng_.current.end() ? ci->second : NAN;
                ListRow r;
                r.key = RowKey(e.key, e.start);
                r.cells = {W(e.base),
                           Fmt(L"%.2f%%", e.maxSpread),
                           Fmt(L"%.2f%%", e.lastSpread),
                           std::isnan(cur) ? std::wstring(L"—") : Fmt(L"%.2f%%", cur),
                           KindName(e.kind, e.buy),
                           BuyAction(e.buy),
                           SellAction(e.sell),
                           FmtTime(e.start, true),
                           FmtDuration(e.end - e.start),
                           AgoText(e.active, e.end, now)};
                r.sort = {NAN, e.maxSpread, e.lastSpread, std::isnan(cur) ? -1e9 : cur, NAN, NAN, NAN, e.start,
                          e.end - e.start, e.active ? -1.0 : now - e.end};
                r.cellColor[1] = e.maxSpread >= 2 * minSpreadShown_ ? col::green : col::yellow;
                // сейчас: зелёный — снова выше порога «Спред от», красный — спред ушёл в минус
                r.cellColor[3] = std::isnan(cur)            ? col::muted
                                 : cur >= minSpreadShown_ ? col::green
                                 : cur <= 0                ? col::red
                                                           : col::text;
                r.cellColor[5] = RGB(110, 231, 183);
                r.cellColor[6] = RGB(252, 165, 165);
                r.cellColor[9] = e.active ? col::green : col::muted;
                histModel_.rows.push_back(std::move(r));
            }
        }
        ListApply(hlist_);
    }

    void SaveHistory(bool force = false) {
        lastHistSave_ = NowMs() / 1000.0;
        std::vector<std::string> lines;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            if (!eng_.histDirty && !force) return;
            eng_.histDirty = false;
            lines.reserve(eng_.history.size());
            char buf[256];
            for (const auto& e : eng_.history) {
                snprintf(buf, sizeof buf, "%.0f,%.0f,%s,%d,%d%c,%d%c,%.4f,%.4f", e.start, e.end, e.base.c_str(), e.kind,
                         e.buy.ex, e.buy.spot ? 's' : 'f', e.sell.ex, e.sell.spot ? 's' : 'f', e.maxSpread,
                         e.lastSpread);
                lines.push_back(buf);
            }
        }
        WriteCsvRows(HistoryFile(L"arbitrage.csv"), kHistHeader, lines);
    }

    void LoadHistory() {
        std::vector<std::vector<std::string>> rows;
        if (!ReadCsvRows(HistoryFile(L"arbitrage.csv"), rows)) return;
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.ClearHistory();
        for (auto& c : rows) {
            if (c.size() < 8) continue;
            Episode e;
            e.start = atof(c[0].c_str());
            e.end = atof(c[1].c_str());
            e.base = c[2];
            e.kind = atoi(c[3].c_str());
            if (e.start <= 0 || e.base.empty() || e.kind < 0 || e.kind >= K_COUNT || !ParseLeg(c[4], e.buy) ||
                !ParseLeg(c[5], e.sell))
                continue;
            e.maxSpread = atof(c[6].c_str());
            e.lastSpread = atof(c[7].c_str());
            e.key = MakeKey(e.kind, e.buy, e.sell, e.base);
            eng_.AddEpisode(e);
        }
        eng_.histDirty = false;
    }

    void RequestCandles() {
        std::string key = SelPair(), base;
        int kind;
        Leg buy, sell;
        if (!ParseKey(key, kind, buy, sell, base)) return;
        int tf = Tf();
        int req = ++creq_;
        cBusy_ = true;
        cLast_ = NowMs() / 1000.0;
        cPendingKey_ = key;
        cPendingTf_ = tf;
        HWND target = hwnd;
        std::thread([this, req, base, buy, sell, tf, target] {
            std::vector<Candle> a, b;
            std::string ea, eb;
            std::thread other([&] { FetchCandles(sell.ex, sell.spot, base, tf, 600, b, eb); });
            FetchCandles(buy.ex, buy.spot, base, tf, 600, a, ea);
            other.join();
            {
                std::lock_guard<std::mutex> lk(cmx_);
                if (req != creq_) return;  // уже запросили другую связку
                cBuy_.swap(a);
                cSell_.swap(b);
                cErrBuy_ = ea;
                cErrSell_ = eb;
            }
            PostMessageW(target, WM_APP_CANDLES, req, 0);
        }).detach();
    }

    void ApplySettings() {
        Settings s;
        for (int e = 0; e < EX_COUNT; ++e) s.ex[e] = IsOn(ex_[e]);
        for (int k = 0; k < K_COUNT; ++k) s.kind[k] = IsOn(kind_[k]);
        s.minSpread = GetNum(min_, 3);
        s.maxSpread = GetNum(max_, 20);
        s.minVol = GetNum(vol_, 10000);
        s.fee = GetNum(fee_, 0.3);
        s.interval = std::max(1, (int)GetNum(int_, 3));
        s.csv = IsOn(csv_);
        minSpreadShown_ = s.minSpread > 0 ? s.minSpread : 1;
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.settings = s;
    }

    void UpdateDetails() {
        PairChartData d;
        d.light = IsOn(light_);
        d.tfMin = Tf();
        bool sellCandles = SendMessageW(src_, CB_GETCURSEL, 0, 0) == 1;
        d.bookMode = SendMessageW(spr_, CB_GETCURSEL, 0, 0) != 1;
        const std::string key = SelPair();
        d.viewKey = key + "|" + std::to_string(d.tfMin) + (sellCandles ? "s" : "b");
        int kind;
        Leg buy, sell;
        std::string base;
        bool have = ParseKey(key, kind, buy, sell, base);
        std::vector<BookPoint> book;
        if (have) {
            d.coin = W(base);
            d.buyLeg = LegName(buy);
            d.sellLeg = LegName(sell);
            d.buyWord = buy.spot ? L"КУПИТЬ" : L"ЛОНГ";
            d.sellWord = sell.spot ? L"ПРОДАТЬ" : L"ШОРТ";
            d.spreadTitle = BuyAction(buy) + L"  →  " + SellAction(sell);
            d.candleLeg = sellCandles ? d.sellLeg : d.buyLeg;
            std::lock_guard<std::mutex> lk(eng_.mx);
            auto it = eng_.tracks.find(key);
            if (it != eng_.tracks.end() && !std::isnan(it->second.live)) {
                const Track& t = it->second;
                d.buyPrice = t.buyPrice;
                d.sellPrice = t.sellPrice;
                d.liveSpread = t.live;
                if (d.bookMode) book.assign(t.book.begin(), t.book.end());
                d.note = Fmt(L"чистыми %.2f%%", d.liveSpread - eng_.settings.fee);
                if (!eng_.Running()) d.note += L"   сканер остановлен — цены на момент остановки";
                else if (t.inFilter) d.note += L"   держится " + FmtDuration(eng_.lastScan - t.since);
                else d.note += L"   сейчас не проходит фильтр";
            } else {
                d.note = eng_.Running() ? L"живые цены появятся после следующего обновления"
                                        : L"сканер остановлен — живых цен нет, нажми «Запустить»";
            }
        }
        std::wstring cs;
        if (!have) {
            d.message = histMode_ ? L"Выбери связку в истории — здесь появится её текущий график"
                                  : L"Выбери связку в таблице — здесь появится график цены и спреда";
        } else if (cKey_ != key || cTf_ != d.tfMin) {
            d.message = L"Загружаю свечи с бирж…";
            cs = L"загрузка…";
        } else {
            const auto& master = sellCandles ? uiSell_ : uiBuy_;
            if (master.empty()) {
                d.message = L"Не удалось загрузить свечи " + d.candleLeg + L": " +
                            W(sellCandles ? uiErrSell_ : uiErrBuy_);
            } else {
                d.candles = master;
                // спред по ценам закрытия: (продажа − покупка) / покупка, свечи сопоставляются по времени
                std::unordered_map<long long, double> pb, ps;
                for (auto& c : uiBuy_) pb[std::llround(c.t)] = c.c;
                for (auto& c : uiSell_) ps[std::llround(c.t)] = c.c;
                d.spread.assign(master.size(), NAN);
                d.spreadBook.assign(master.size(), 0);
                for (size_t i = 0; i < master.size(); ++i) {
                    long long t = std::llround(master[i].t);
                    auto a = pb.find(t), b = ps.find(t);
                    if (a != pb.end() && b != ps.end() && a->second > 0)
                        d.spread[i] = (b->second - a->second) / a->second * 100.0;
                }
                // по стакану: для каждой свечи берём последнее записанное значение внутри её интервала
                if (d.bookMode && !book.empty()) {
                    long long span = 60LL * d.tfMin;
                    std::unordered_map<long long, double> byBucket;
                    for (auto& p : book) byBucket[p.minute / span] = p.spread;  // по возрастанию — побеждает последнее
                    for (size_t i = 0; i < master.size(); ++i) {
                        auto it = byBucket.find(std::llround(master[i].t) / span);
                        if (it == byBucket.end()) continue;
                        d.spread[i] = it->second;
                        d.spreadBook[i] = 1;
                    }
                }
                if (!d.bookMode && (uiBuy_.empty() || uiSell_.empty()))
                    d.note = L"спред по свечам недоступен: " + W(uiBuy_.empty() ? uiErrBuy_ : uiErrSell_);
            }
            cs = Fmt(L"свечей: %d  ·  обновлено в %ls", (int)master.size(), FmtTime(cLoadedAt_).c_str());
            if (cBusy_) cs += L"  ·  обновляю…";
        }
        SetText(cstat_, cs);
        PairChartSet(chart_, d);
    }
};

}  // namespace

Page* CreateArbPage() { return new ArbPage(); }
