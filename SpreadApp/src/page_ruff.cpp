// Раздел «Ёрши»: переписанный ersha_all_pairs.py — ищет стаканы, забитые мелкими заявками роботов.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <thread>

#include "history.h"
#include "net.h"
#include "pages.h"
#include "pairchart.h"

namespace {

struct Settings {
    int ex = EX_BINGX;
    int pairs = 300, depth = 50, minOrders = 30;
    double maxSpread = 0.1, maxAvg = 50;
};

struct Found {
    std::string base;
    double spread = 0, bidVol = 0, askVol = 0, avg = 0, vol24 = 0;
    int bids = 0, asks = 0;
};

// История: пара хоть раз попадала в результаты скана
struct Hist {
    int ex = 0;
    std::string base;
    double first = 0, last = 0, spread = 0, avg = 0, vol24 = 0;
    int times = 0, bids = 0, asks = 0;
};

std::string ItemKey(int ex, const std::string& base) { return std::to_string(ex) + "|" + base; }
bool ParseItem(const std::string& key, int& ex, std::string& base) {
    size_t p = key.find('|');
    if (p == std::string::npos || p == 0) return false;
    ex = atoi(key.substr(0, p).c_str());
    base = key.substr(p + 1);
    return ex >= 0 && ex < EX_COUNT && !base.empty();
}

class Engine {
public:
    std::mutex mx;
    std::vector<Found> found;
    std::atomic<int> done{0}, total{0}, errors{0};
    std::string lastError;  // под mx
    std::wstring stage;     // под mx
    std::map<std::string, Hist> history;  // под mx: "биржа|монета"
    bool histDirty = false;               // под mx

    bool Running() const { return running_; }
    int Gen() const { return gen_; }
    void Start(HWND notify, const Settings& s) {
        notify_ = notify;
        running_ = true;
        int gen = ++gen_;
        {
            std::lock_guard<std::mutex> lk(mx);
            found.clear();
            lastError.clear();
            stage = L"Загружаю список пар…";
        }
        done = 0;
        total = 0;
        errors = 0;
        std::thread([this, gen, s] { Run(gen, s); }).detach();
    }
    void Stop() {
        running_ = false;
        ++gen_;
    }

private:
    std::atomic<bool> running_{false};
    std::atomic<int> gen_{0};
    HWND notify_ = nullptr;

    void Run(int gen, Settings s) {
        Market spot;
        std::string err;
        if (!FetchSpot(s.ex, spot, err)) {
            std::lock_guard<std::mutex> lk(mx);
            lastError = err;
            errors++;
            Finish(gen);
            return;
        }
        // Самые ликвидные пары — первыми
        std::vector<std::pair<std::string, double>> list;
        for (auto& kv : spot) list.emplace_back(kv.first, kv.second.vol);
        std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.second > b.second; });
        if ((int)list.size() > s.pairs) list.resize(s.pairs);
        total = (int)list.size();
        {
            std::lock_guard<std::mutex> lk(mx);
            stage = L"Проверяю стаканы…";
        }
        PostMessageW(notify_, WM_APP_RUFF, gen, 0);

        std::atomic<int> next{0};
        int depth = std::max(s.depth, s.minOrders);
        auto worker = [&] {
            for (;;) {
                if (gen_ != gen) return;
                int i = next++;
                if (i >= (int)list.size()) return;
                Book b;
                std::string e;
                bool ok = FetchBook(s.ex, list[i].first, depth, b, e);
                if (gen_ != gen) return;  // скан остановили, пока ждали ответ
                if (!ok) {
                    errors++;
                    std::lock_guard<std::mutex> lk(mx);
                    lastError = e;
                } else {
                    Analyze(list[i].first, list[i].second, b, s);
                }
                done++;
                PostMessageW(notify_, WM_APP_RUFF, gen, 0);
                Sleep(60);  // бережём лимиты запросов
            }
        };
        std::thread t1(worker), t2(worker), t3(worker);
        t1.join();
        t2.join();
        t3.join();
        Finish(gen);
    }

    void Finish(int gen) {
        if (gen_ != gen) return;  // устаревший запуск
        running_ = false;
        PostMessageW(notify_, WM_APP_RUFF_DONE, gen, 0);
    }

    void Analyze(const std::string& base, double vol24, const Book& b, const Settings& s) {
        if ((int)b.bids.size() < s.minOrders || (int)b.asks.size() < s.minOrders) return;
        double bestBid = b.bids[0].first, bestAsk = b.asks[0].first;
        if (bestBid <= 0) return;
        double spread = (bestAsk - bestBid) / bestBid * 100.0;
        double bidVol = 0, askVol = 0;
        for (auto& l : b.bids) bidVol += l.first * l.second;
        for (auto& l : b.asks) askVol += l.first * l.second;
        double avgBid = bidVol / b.bids.size(), avgAsk = askVol / b.asks.size();
        bool spam = avgBid < s.maxAvg || avgAsk < s.maxAvg;
        if (spread <= s.maxSpread && spam) {
            Found f;
            f.base = base;
            f.spread = spread;
            f.bidVol = bidVol;
            f.askVol = askVol;
            f.avg = (avgBid + avgAsk) / 2;
            f.bids = (int)b.bids.size();
            f.asks = (int)b.asks.size();
            f.vol24 = vol24;
            double now = NowMs() / 1000.0;
            std::lock_guard<std::mutex> lk(mx);
            found.push_back(f);
            Hist& h = history[ItemKey(s.ex, base)];
            if (h.times == 0) {
                h.ex = s.ex;
                h.base = base;
                h.first = now;
            }
            h.times++;
            h.last = now;
            h.spread = spread;
            h.avg = f.avg;
            h.vol24 = vol24;
            h.bids = f.bids;
            h.asks = f.asks;
            histDirty = true;
        }
    }
};

enum {
    ID_START = 300,
    ID_EX,
    ID_PAIRS,
    ID_DEPTH,
    ID_SPREAD,
    ID_ORDERS,
    ID_AVG,
    ID_LIST = 320,
    ID_HLIST,
    ID_CHART,
    ID_TF,
    ID_LIGHT,
    ID_VNOW = 330,
    ID_VHIST,
    ID_HCLEAR,
};
enum { TIMER_CHART = 1 };

const int kTf[] = {1, 5, 15, 60};
const char* kHistHeader = "first,last,exchange,coin,times,spread_pct,bids,asks,avg_order_usd,vol24_usd";

struct ChartLoad {
    std::string key;
    int tf = 1;
    std::vector<Candle> candles;
    std::string err;
};

class RuffPage : public Page {
public:
    const wchar_t* Name() override { return L"Поиск «ершей»"; }

    void Create() override {
        title_ = MakeLabel(hwnd, L"Поиск «ершей» в стаканах", col::text, g_fontTitle);
        hint_ = MakeLabel(hwnd,
                          L"«Ёрш» — пара, где стакан плотно забит мелкими заявками роботов, а спред подозрительно узкий. "
                          L"Сканер берёт самые ликвидные спотовые пары биржи, загружает их стаканы и показывает "
                          L"подозрительные. Проверка 300 пар занимает примерно полминуты.",
                          col::muted, g_font, 0, true);
        start_ = MakeButton(hwnd, ID_START, L"▶  Сканировать", BTN_PRIMARY);

        l0_ = MakeLabel(hwnd, L"Биржа", col::muted);
        ex_ = MakeCombo(hwnd, ID_EX);
        // только биржи со спотом (ершей ищем в стаканах спота); в каждом пункте хранится номер биржи
        for (int e = 0; e < EX_COUNT; ++e) {
            if (!ExHasSpot(e)) continue;
            int i = (int)SendMessageW(ex_, CB_ADDSTRING, 0, (LPARAM)ExName(e));
            SendMessageW(ex_, CB_SETITEMDATA, i, e);
        }
        SendMessageW(ex_, CB_SETCURSEL, 0, 0);
        l1_ = MakeLabel(hwnd, L"Сколько пар (топ по объёму)", col::muted);
        pairs_ = MakeEdit(hwnd, ID_PAIRS, L"300");
        l2_ = MakeLabel(hwnd, L"Глубина стакана", col::muted);
        depth_ = MakeEdit(hwnd, ID_DEPTH, L"50");
        l3_ = MakeLabel(hwnd, L"Спред до", col::muted);
        spread_ = MakeEdit(hwnd, ID_SPREAD, L"0.1");
        l4_ = MakeLabel(hwnd, L"%   заявок не меньше", col::muted);
        orders_ = MakeEdit(hwnd, ID_ORDERS, L"30");
        l5_ = MakeLabel(hwnd, L"средняя заявка до $", col::muted);
        avg_ = MakeEdit(hwnd, ID_AVG, L"50");

        vnow_ = MakeButton(hwnd, ID_VNOW, L"Последний скан", BTN_PRIMARY);
        vhist_ = MakeButton(hwnd, ID_VHIST, L"История", BTN_NORMAL);
        hinfo_ = MakeLabel(hwnd, L"", col::muted);
        hclear_ = MakeButton(hwnd, ID_HCLEAR, L"Очистить историю", BTN_NORMAL);
        ShowWindow(hclear_, SW_HIDE);

        list_ = MakeList(hwnd, ID_LIST,
                         {{L"Пара", 130, false},
                          {L"Спред", 90, true},
                          {L"Заявок (покупка / продажа)", 190, true},
                          {L"Объём покупок, $", 130, true},
                          {L"Объём продаж, $", 130, true},
                          {L"Средняя заявка, $", 130, true},
                          {L"Объём 24ч, $", 120, true}},
                         &model_);
        model_.sortCol = 1;
        model_.sortDesc = false;
        hlist_ = MakeList(hwnd, ID_HLIST,
                          {{L"Биржа", 70, false},
                           {L"Пара", 120, false},
                           {L"Спред", 84, true},
                           {L"Заявок", 84, true},
                           {L"Средняя заявка, $", 136, true},
                           {L"Объём 24ч, $", 110, true},
                           {L"Найдена раз", 100, true},
                           {L"Впервые", 106, true},
                           {L"Последний раз", 210, true}},
                          &histModel_);
        histModel_.sortCol = 8;
        ShowWindow(hlist_, SW_HIDE);

        lblChart_ = MakeLabel(hwnd, L"График:", col::muted);
        tf_ = MakeCombo(hwnd, ID_TF);
        for (const wchar_t* s : {L"1 минута", L"5 минут", L"15 минут", L"1 час"})
            SendMessageW(tf_, CB_ADDSTRING, 0, (LPARAM)s);
        SendMessageW(tf_, CB_SETCURSEL, 0, 0);
        light_ = MakeToggle(hwnd, ID_LIGHT, L"Светлый фон", false);
        cstat_ = MakeLabel(hwnd, L"", col::muted);
        chart_ = MakePairChart(hwnd, ID_CHART);
        status_ = MakeLabel(hwnd, L"Выбери биржу и нажми «Сканировать».", col::muted);
        SetTimer(hwnd, TIMER_CHART, 30000, nullptr);
        UpdateChart();
    }

    void Layout(int w, int h) override {
        int pad = S(20);
        int bw = S(160);
        MoveWindow(title_, pad, S(14), w - 2 * pad - bw, S(36), TRUE);
        MoveWindow(start_, w - pad - bw, S(14), bw, S(38), TRUE);
        MoveWindow(hint_, pad, S(54), w - 2 * pad, S(40), TRUE);
        Flow f(pad, S(100), w - pad);
        f.Add(l0_);
        f.Add(ex_, S(110), S(14));
        f.Add(l1_);
        f.Add(pairs_, S(64), S(14));
        f.Add(l2_);
        f.Add(depth_, S(56), S(14));
        f.NewLine();
        f.Add(l3_);
        f.Add(spread_, S(64));
        f.Add(l4_);
        f.Add(orders_, S(56), S(14));
        f.Add(l5_);
        f.Add(avg_, S(64));

        int y = f.Bottom() + S(12);
        int segH = S(30), segW = S(170), clearW = S(170);
        MoveWindow(vnow_, pad, y, segW, segH, TRUE);
        MoveWindow(vhist_, pad + segW + S(4), y, S(150), segH, TRUE);
        int ix = pad + segW + S(150) + S(18);
        MoveWindow(hinfo_, ix, y + S(6), std::max(S(50), w - pad - clearW - S(12) - ix), S(20), TRUE);
        MoveWindow(hclear_, w - pad - clearW, y, clearW, segH, TRUE);
        y += segH + S(6);

        int statusH = S(24);
        int bottom = h - statusH - S(12);
        int avail = std::max(S(320), bottom - y);
        int listH = avail * 38 / 100;
        MoveWindow(list_, pad, y, w - 2 * pad, listH, TRUE);
        MoveWindow(hlist_, pad, y, w - 2 * pad, listH, TRUE);
        y += listH + S(8);
        Flow g(pad, y, w - pad);
        g.Add(lblChart_);
        g.Add(tf_, S(120), S(14));
        g.Add(light_, -1, S(14));
        g.Add(cstat_, std::max(S(120), w - pad - g.x));
        y = g.Bottom() + S(6);
        MoveWindow(chart_, pad, y, w - 2 * pad, std::max(S(160), bottom - y), TRUE);
        MoveWindow(status_, pad, h - statusH - S(8), w - 2 * pad, statusH, TRUE);
    }

    void OnCommand(int id, int code, HWND) override {
        if ((id == ID_VNOW || id == ID_VHIST) && code == BN_CLICKED) {
            SetMode(id == ID_VHIST);
            return;
        }
        if (id == ID_HCLEAR && code == BN_CLICKED) {
            if (!AskClearHistory(hwnd, L"Поиск «ершей»")) return;
            {
                std::lock_guard<std::mutex> lk(eng_.mx);
                eng_.history.clear();
                eng_.histDirty = true;
            }
            SaveHistory(true);
            RefreshHistory();
            UpdateCounts();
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
        if (id != ID_START || code != BN_CLICKED) return;
        if (eng_.Running()) {
            eng_.Stop();
            SetDone(L"Остановлено.");
            return;
        }
        Settings s;
        s.ex = SelectedEx();
        s.pairs = std::max(1, (int)GetNum(pairs_, 300));
        s.depth = std::min(100, std::max(5, (int)GetNum(depth_, 50)));
        s.maxSpread = GetNum(spread_, 0.1);
        s.minOrders = std::min(100, std::max(1, (int)GetNum(orders_, 30)));
        s.maxAvg = GetNum(avg_, 50);
        exName_ = ExName(s.ex);
        scanEx_ = s.ex;
        eng_.Start(hwnd, s);
        SetText(start_, L"■  Остановить");
        SetButtonKind(start_, BTN_DANGER);
        model_.rows.clear();
        ListApply(list_);
        SetText(status_, L"Загружаю список пар…");
        RefreshNav();
    }

    void OnSelect(int listId) override {
        ListModel* m = listId == ID_LIST ? &model_ : listId == ID_HLIST ? &histModel_ : nullptr;
        if (!m) return;
        selItem_ = ItemOfRow(m->selectedKey);
        RequestChart();
        UpdateChart();
    }

    void OnTimer(UINT_PTR id) override {
        if (id == TIMER_CHART && !selItem_.empty() && !loader_.busy && IsWindowVisible(hwnd)) RequestChart();
    }

    void OnApp(UINT msg, WPARAM wp, LPARAM) override {
        if (msg == WM_APP_CANDLES) {
            if (loader_.Take(wp, shown_)) {
                loadedAt_ = NowMs() / 1000.0;
                UpdateChart();
            }
            return;
        }
        if ((int)wp != eng_.Gen()) return;  // сообщение от прошлого запуска
        if (msg == WM_APP_RUFF) {
            Refresh();
            std::wstring s = Fmt(L"%ls: проверено %d из %d пар  ·  найдено: %d", exName_.c_str(), eng_.done.load(),
                                 eng_.total.load(), (int)model_.rows.size());
            if (eng_.errors > 0) {
                std::lock_guard<std::mutex> lk(eng_.mx);
                s += Fmt(L"  ·  ошибок: %d (%ls)", eng_.errors.load(), W(eng_.lastError).c_str());
            }
            SetText(status_, s);
            SetLabelColor(status_, eng_.errors > 0 ? col::yellow : col::muted);
        } else if (msg == WM_APP_RUFF_DONE) {
            Refresh();
            std::wstring s;
            if (model_.rows.empty())
                s = Fmt(L"%ls: проверено %d пар — «ершей» не найдено, рынок чистый.", exName_.c_str(), eng_.done.load());
            else
                s = Fmt(L"%ls: проверено %d пар — найдено подозрительных: %d.", exName_.c_str(), eng_.done.load(),
                        (int)model_.rows.size());
            if (eng_.errors > 0) {
                std::lock_guard<std::mutex> lk(eng_.mx);
                s += Fmt(L"  Ошибок: %d (последняя: %ls).", eng_.errors.load(), W(eng_.lastError).c_str());
            }
            SetDone(s);
            SaveHistory();
        }
    }

    bool IsRunning() override { return eng_.Running(); }
    void Stop() override { eng_.Stop(); }

    void Save() override {
        const wchar_t* sec = L"ruff";
        IniPut(sec, L"exchange", Fmt(L"%d", SelectedEx()));
        IniSaveEdit(sec, L"pairs", pairs_);
        IniSaveEdit(sec, L"depth", depth_);
        IniSaveEdit(sec, L"maxSpread", spread_);
        IniSaveEdit(sec, L"minOrders", orders_);
        IniSaveEdit(sec, L"maxAvg", avg_);
        IniPut(sec, L"chartTf", Fmt(L"%d", (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0)));
        IniSaveToggle(sec, L"chartLight", light_);
        IniPut(sec, L"view", histMode_ ? L"history" : L"now");
        SaveHistory(true);
    }
    void Load() override {
        const wchar_t* sec = L"ruff";
        int e = _wtoi(IniGet(sec, L"exchange", L"0").c_str());
        int n = (int)SendMessageW(ex_, CB_GETCOUNT, 0, 0);
        for (int i = 0; i < n; ++i)
            if ((int)SendMessageW(ex_, CB_GETITEMDATA, i, 0) == e) SendMessageW(ex_, CB_SETCURSEL, i, 0);
        IniLoadEdit(sec, L"pairs", pairs_);
        IniLoadEdit(sec, L"depth", depth_);
        IniLoadEdit(sec, L"maxSpread", spread_);
        IniLoadEdit(sec, L"minOrders", orders_);
        IniLoadEdit(sec, L"maxAvg", avg_);
        int t = _wtoi(IniGet(sec, L"chartTf", L"0").c_str());
        if (t >= 0 && t < 4) SendMessageW(tf_, CB_SETCURSEL, t, 0);
        IniLoadToggle(sec, L"chartLight", light_);
        LoadHistory();
        SetMode(IniGet(sec, L"view", L"now") == L"history");
    }

private:
    Engine eng_;
    ListModel model_, histModel_;
    std::wstring exName_;
    int scanEx_ = 0;
    bool histMode_ = false;
    HWND title_, hint_, start_, l0_, ex_, l1_, pairs_, l2_, depth_, l3_, spread_, l4_, orders_, l5_, avg_;
    HWND vnow_, vhist_, hinfo_, hclear_;
    HWND list_, hlist_, status_;
    HWND lblChart_, tf_, light_, cstat_, chart_;

    std::string selItem_;  // "биржа|монета"
    BgLoader<ChartLoad> loader_;
    ChartLoad shown_;
    double loadedAt_ = 0;

    // номер биржи, выбранной в списке «Биржа»
    int SelectedEx() {
        int i = (int)SendMessageW(ex_, CB_GETCURSEL, 0, 0);
        int e = i >= 0 ? (int)SendMessageW(ex_, CB_GETITEMDATA, i, 0) : 0;
        return e >= 0 && e < EX_COUNT ? e : 0;
    }

    int Tf() {
        int i = (int)SendMessageW(tf_, CB_GETCURSEL, 0, 0);
        return kTf[(i >= 0 && i < 4) ? i : 0];
    }

    void SetDone(const std::wstring& s) {
        SetText(start_, L"▶  Сканировать");
        SetButtonKind(start_, BTN_PRIMARY);
        SetText(status_, s);
        RefreshNav();
    }

    void SetMode(bool hist) {
        histMode_ = hist;
        SetSegment(vnow_, vhist_, hist);
        ShowWindow(list_, hist ? SW_HIDE : SW_SHOW);
        ShowWindow(hlist_, hist ? SW_SHOW : SW_HIDE);
        ShowWindow(hclear_, hist ? SW_SHOW : SW_HIDE);
        if (hist) RefreshHistory();
        UpdateCounts();
    }

    void UpdateCounts() {
        size_t nh;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            nh = eng_.history.size();
        }
        SetText(vnow_, Fmt(L"Последний скан · %d", (int)model_.rows.size()));
        SetText(vhist_, Fmt(L"История · %d", (int)nh));
        SetText(hinfo_, histMode_ ? L"Все пары, которые находились в прошлых сканах. Нажми строку — текущий график."
                                  : L"Результат последнего скана. Нажми строку — график цены пары.");
    }

    void Refresh() {
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            if (eng_.found.size() == model_.rows.size()) return;
            model_.rows.clear();
            for (const auto& f : eng_.found) {
                ListRow r;
                r.key = ItemKey(scanEx_, f.base);
                r.cells = {W(f.base) + L"/USDT",
                           Fmt(L"%.4f%%", f.spread),
                           Fmt(L"%d / %d", f.bids, f.asks),
                           Fmt(L"%.2f", f.bidVol),
                           Fmt(L"%.2f", f.askVol),
                           Fmt(L"%.2f", f.avg),
                           FmtVol(f.vol24)};
                r.sort = {NAN, f.spread, (double)(f.bids + f.asks), f.bidVol, f.askVol, f.avg, f.vol24};
                r.color = f.spread < 0.02 ? col::red : col::yellow;
                model_.rows.push_back(std::move(r));
            }
        }
        ListApply(list_);
        if (histMode_) RefreshHistory();
        UpdateCounts();
    }

    void RefreshHistory() {
        double now = NowMs() / 1000.0;
        histModel_.rows.clear();
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            for (const auto& kv : eng_.history) {
                const Hist& h = kv.second;
                ListRow r;
                r.key = kv.first;
                r.cells = {ExName(h.ex),
                           W(h.base) + L"/USDT",
                           Fmt(L"%.4f%%", h.spread),
                           Fmt(L"%d / %d", h.bids, h.asks),
                           Fmt(L"%.2f", h.avg),
                           FmtVol(h.vol24),
                           Fmt(L"%d", h.times),
                           FmtTime(h.first, true),
                           FmtTime(h.last, true) + L"  (" + FmtDuration(now - h.last) + L" назад)"};
                r.sort = {NAN, NAN, h.spread, (double)(h.bids + h.asks), h.avg, h.vol24, (double)h.times, h.first,
                          h.last};
                r.color = h.spread < 0.02 ? col::red : col::yellow;
                histModel_.rows.push_back(std::move(r));
            }
        }
        ListApply(hlist_);
    }

    void SaveHistory(bool force = false) {
        std::vector<std::string> lines;
        {
            std::lock_guard<std::mutex> lk(eng_.mx);
            if (!eng_.histDirty && !force) return;
            eng_.histDirty = false;
            char buf[256];
            for (const auto& kv : eng_.history) {
                const Hist& h = kv.second;
                snprintf(buf, sizeof buf, "%.0f,%.0f,%d,%s,%d,%.6f,%d,%d,%.4f,%.2f", h.first, h.last, h.ex,
                         h.base.c_str(), h.times, h.spread, h.bids, h.asks, h.avg, h.vol24);
                lines.push_back(buf);
            }
        }
        WriteCsvRows(HistoryFile(L"ruff.csv"), kHistHeader, lines);
    }

    void LoadHistory() {
        std::vector<std::vector<std::string>> rows;
        if (!ReadCsvRows(HistoryFile(L"ruff.csv"), rows)) return;
        std::lock_guard<std::mutex> lk(eng_.mx);
        eng_.history.clear();
        for (auto& c : rows) {
            if (c.size() < 10) continue;
            Hist h;
            h.first = atof(c[0].c_str());
            h.last = atof(c[1].c_str());
            h.ex = atoi(c[2].c_str());
            h.base = c[3];
            if (h.first <= 0 || h.ex < 0 || h.ex >= EX_COUNT || h.base.empty()) continue;
            h.times = atoi(c[4].c_str());
            h.spread = atof(c[5].c_str());
            h.bids = atoi(c[6].c_str());
            h.asks = atoi(c[7].c_str());
            h.avg = atof(c[8].c_str());
            h.vol24 = atof(c[9].c_str());
            eng_.history[ItemKey(h.ex, h.base)] = h;
        }
        eng_.histDirty = false;
    }

    void RequestChart() {
        int ex;
        std::string base;
        if (!ParseItem(selItem_, ex, base)) return;
        std::string key = selItem_;
        int tf = Tf();
        loader_.Start(hwnd, WM_APP_CANDLES, [ex, base, key, tf](ChartLoad& r) {
            r.key = key;
            r.tf = tf;
            FetchCandles(ex, true, base, tf, 600, r.candles, r.err);
        });
    }

    void UpdateChart() {
        PairChartData d;
        d.light = IsOn(light_);
        d.tfMin = Tf();
        d.viewKey = selItem_ + "|" + std::to_string(d.tfMin);
        d.lower = false;
        int ex;
        std::string base;
        std::wstring cs;
        if (!ParseItem(selItem_, ex, base)) {
            d.message = L"Выбери пару в таблице — здесь появится её график";
        } else {
            d.coin = W(base);
            d.candleLeg = std::wstring(ExName(ex)) + L" спот";
            if (shown_.key != selItem_ || shown_.tf != d.tfMin) {
                d.message = L"Загружаю свечи…";
                cs = L"загрузка…";
            } else if (shown_.candles.empty()) {
                d.message = L"Не удалось загрузить свечи " + d.candleLeg + L": " + W(shown_.err);
            } else {
                d.candles = shown_.candles;
                cs = Fmt(L"свечей: %d  ·  обновлено в %ls", (int)d.candles.size(), FmtTime(loadedAt_).c_str());
                if (loader_.busy) cs += L"  ·  обновляю…";
            }
        }
        SetText(cstat_, cs);
        PairChartSet(chart_, d);
    }
};

}  // namespace

Page* CreateRuffPage() { return new RuffPage(); }
