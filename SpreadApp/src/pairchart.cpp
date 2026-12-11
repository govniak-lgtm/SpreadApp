#include "pairchart.h"

#include <windowsx.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <ctime>

namespace {

struct Pal {
    COLORREF bg, grid, border, text, muted, axisText;
    COLORREF up, down, volUp, volDown;
    COLORREF line, fillUp, fillDown, zero;
    COLORREF hiLabel, loLabel, curLabel;
    COLORREF buyBg, buyFg, sellBg, sellFg;
    COLORREF cross, crossBox;
};

COLORREF Blend(COLORREF a, COLORREF b, double k) {  // k — доля цвета a
    return RGB((int)(GetRValue(a) * k + GetRValue(b) * (1 - k)), (int)(GetGValue(a) * k + GetGValue(b) * (1 - k)),
               (int)(GetBValue(a) * k + GetBValue(b) * (1 - k)));
}

Pal MakePal(bool light) {
    Pal p{};
    p.up = RGB(38, 166, 154);
    p.down = RGB(239, 83, 80);
    p.line = RGB(41, 98, 255);
    if (light) {
        p.bg = RGB(255, 255, 255);
        p.grid = RGB(240, 243, 250);
        p.border = RGB(224, 227, 235);
        p.text = RGB(19, 23, 34);
        p.muted = RGB(120, 123, 134);
        p.axisText = RGB(19, 23, 34);
        p.hiLabel = RGB(100, 160, 250);
        p.loLabel = RGB(242, 120, 120);
        p.buyBg = RGB(200, 238, 212);
        p.buyFg = RGB(16, 110, 60);
        p.sellBg = RGB(250, 212, 214);
        p.sellFg = RGB(168, 30, 40);
        p.cross = RGB(150, 153, 164);
        p.crossBox = RGB(19, 23, 34);
    } else {
        p.bg = RGB(22, 26, 37);
        p.grid = RGB(36, 40, 52);
        p.border = RGB(54, 58, 72);
        p.text = RGB(209, 212, 220);
        p.muted = RGB(120, 123, 134);
        p.axisText = RGB(178, 181, 190);
        p.hiLabel = RGB(56, 118, 230);
        p.loLabel = RGB(200, 70, 72);
        p.buyBg = RGB(27, 67, 50);
        p.buyFg = RGB(110, 231, 183);
        p.sellBg = RGB(92, 26, 26);
        p.sellFg = RGB(252, 165, 165);
        p.cross = RGB(110, 114, 130);
        p.crossBox = RGB(64, 70, 92);
    }
    p.volUp = Blend(p.up, p.bg, 0.40);
    p.volDown = Blend(p.down, p.bg, 0.40);
    p.fillUp = Blend(RGB(76, 175, 80), p.bg, light ? 0.18 : 0.22);
    p.fillDown = Blend(RGB(242, 54, 69), p.bg, light ? 0.18 : 0.22);
    p.zero = Blend(p.muted, p.bg, 0.8);
    p.curLabel = p.line;
    return p;
}

struct State {
    PairChartData d;
    int vis = 0;  // сколько последних свечей видно (0 — все)
    int mx = -1, my = -1;
    bool tracking = false;
};

double NiceStep(double range, double count) {
    if (!(range > 0)) return 1;
    double raw = range / std::max(1.0, count);
    double mag = std::pow(10.0, std::floor(std::log10(raw)));
    double n = raw / mag;
    return (n < 1.5 ? 1 : n < 3 ? 2 : n < 7 ? 5 : 10) * mag;
}

int StepDecimals(double step) {
    int d = (int)-std::floor(std::log10(step) + 1e-9);
    return std::max(0, std::min(10, d));
}

long long TzOffsetSec() {
    static long long off = [] {
        time_t now = time(nullptr);
        struct tm lt {}, gt {};
        localtime_s(&lt, &now);
        gmtime_s(&gt, &now);
        lt.tm_isdst = 0;
        gt.tm_isdst = 0;
        return (long long)(mktime(&lt) - mktime(&gt));
    }();
    return off;
}

void Text(HDC dc, int x, int y, const std::wstring& s, COLORREF c, UINT align = TA_LEFT | TA_TOP) {
    SetTextColor(dc, c);
    SetTextAlign(dc, align);
    TextOutW(dc, x, y, s.c_str(), (int)s.size());
}

SIZE Measure(HDC dc, const std::wstring& s) {
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
    return sz;
}

void Box(HDC dc, RECT r, COLORREF bg, int radius) {
    HBRUSH b = CreateSolidBrush(bg);
    HPEN p = CreatePen(PS_SOLID, 1, bg);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    if (radius > 0) RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    else Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}

// Подпись на правой оси (цветной прямоугольник с текстом)
void AxisLabel(HDC dc, int x0, int x1, int y, const std::wstring& s, COLORREF bg, COLORREF fg) {
    SIZE sz = Measure(dc, s);
    RECT r = {x0, y - sz.cy / 2 - S(2), x1, y + sz.cy / 2 + S(2)};
    Box(dc, r, bg, S(4));
    Text(dc, x0 + S(6), r.top + S(2), s, fg);
}

void HLine(HDC dc, int x0, int x1, int y, COLORREF c, int style = PS_SOLID) {
    HPEN p = CreatePen(style, 1, c);
    HGDIOBJ op = SelectObject(dc, p);
    MoveToEx(dc, x0, y, nullptr);
    LineTo(dc, x1, y);
    SelectObject(dc, op);
    DeleteObject(p);
}

void VLine(HDC dc, int x, int y0, int y1, COLORREF c, int style = PS_SOLID) {
    HPEN p = CreatePen(style, 1, c);
    HGDIOBJ op = SelectObject(dc, p);
    MoveToEx(dc, x, y0, nullptr);
    LineTo(dc, x, y1);
    SelectObject(dc, op);
    DeleteObject(p);
}

std::wstring Pct(double v, int dec = 2) { return Fmt(L"%.*f%%", dec, v); }

void Paint(HWND hwnd, HDC out) {
    State* st = (State*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right, h = rc.bottom;
    if (!st || w <= 0 || h <= 0) return;
    HDC dc = CreateCompatibleDC(out);
    HBITMAP bmp = CreateCompatibleBitmap(out, w, h);
    HGDIOBJ obmp = SelectObject(dc, bmp);
    const PairChartData& d = st->d;
    Pal p = MakePal(d.light);
    FillRect(dc, &rc, Brush(p.bg));
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ ofont = SelectObject(dc, g_font);

    int N = (int)d.candles.size();
    if (N == 0) {
        RECT tr = rc;
        SetTextColor(dc, p.muted);
        DrawTextW(dc, d.message.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        BitBlt(out, 0, 0, w, h, dc, 0, 0, SRCCOPY);
        SelectObject(dc, ofont);
        SelectObject(dc, obmp);
        DeleteObject(bmp);
        DeleteDC(dc);
        return;
    }

    int vis = st->vis <= 0 ? N : std::min(N, st->vis);
    vis = std::max(vis, std::min(N, 10));
    int first = N - vis;

    const int axisW = S(86), timeH = S(26), boxW = S(178);
    const bool boxes = d.lower && !d.buyLeg.empty();
    int L = S(6), R = w - axisW;
    int barsR = R - boxW - S(16);
    bool margin = boxes && barsR - L > S(260);
    if (!margin) barsR = R - S(8);
    double bw = (double)(barsR - L) / vis;
    auto X = [&](int i) { return (int)(L + (i - first + 0.5) * bw); };

    int bottomY = h - timeH;
    int T1 = d.lower ? bottomY * 45 / 100 : bottomY;
    int pT = S(34), pB = T1 - S(8);
    int sT = T1 + S(34), sB = bottomY - S(10);
    const std::vector<double> noSpread;
    const std::vector<double>& spread = d.lower ? d.spread : noSpread;

    // наведение мыши
    int hov = -1;
    if (st->mx >= L && st->mx < barsR && st->my >= 0 && st->my < bottomY) {
        hov = first + (int)((st->mx - L) / bw);
        hov = std::max(first, std::min(N - 1, hov));
    }
    int li = hov >= 0 ? hov : N - 1;

    // диапазоны
    double plo = 1e300, phi = -1e300, vmax = 0;
    for (int i = first; i < N; ++i) {
        const Candle& c = d.candles[i];
        plo = std::min(plo, c.l > 0 ? c.l : c.c);
        phi = std::max(phi, c.h > 0 ? c.h : c.c);
        vmax = std::max(vmax, c.v);
    }
    double ppad = (phi - plo) * 0.08;
    if (ppad <= 0) ppad = phi * 0.002 + 1e-12;
    plo -= ppad;
    phi += ppad;
    auto PY = [&](double v) { return (int)(pB - (v - plo) / (phi - plo) * (pB - pT)); };

    double slo = 0, shi = 0;
    bool haveSpread = false;
    for (int i = first; i < N && i < (int)spread.size(); ++i)
        if (!std::isnan(spread[i])) {
            slo = std::min(slo, spread[i]);
            shi = std::max(shi, spread[i]);
            haveSpread = true;
        }
    if (d.lower && haveSpread)
        for (const auto& lv : d.levels) {  // уровни должны попадать в видимую часть
            slo = std::min(slo, lv.v);
            shi = std::max(shi, lv.v);
        }
    double spad = (shi - slo) * 0.14;
    if (spad <= 0) spad = 0.1;
    slo -= spad;
    shi += spad;
    auto SY = [&](double v) { return (int)(sB - (v - slo) / (shi - slo) * (sB - sT)); };

    // --- сетка времени и подписи оси X
    SelectObject(dc, g_fontSmall);
    static const int steps[] = {1, 2, 5, 10, 15, 30, 60, 120, 180, 240, 360, 720, 1440, 2880, 10080};
    double minMinutes = S(84) / bw * d.tfMin;
    int stepMin = 10080;
    for (int s : steps)
        if (s >= minMinutes && s >= d.tfMin) {
            stepMin = s;
            break;
        }
    long long tz = TzOffsetSec();
    int lastLabelX = -1000000;
    for (int i = first; i < N; ++i) {
        long long lm = ((long long)d.candles[i].t + tz) / 60;
        if (lm % stepMin != 0) continue;
        int x = X(i);
        if (x - lastLabelX < S(60)) continue;
        lastLabelX = x;
        VLine(dc, x, 0, bottomY, p.grid);
        bool midnight = lm % 1440 == 0;
        std::wstring s = FmtTime(d.candles[i].t, false).substr(0, 5);
        if (midnight || stepMin >= 1440) s = FmtTime(d.candles[i].t, true).substr(0, 5);
        Text(dc, x, bottomY + S(6), s, p.axisText, TA_CENTER | TA_TOP);
    }

    // --- сетка цены
    double pstep = NiceStep(phi - plo, (pB - pT) / (double)S(46));
    int pdec = StepDecimals(pstep);
    for (double v = std::ceil(plo / pstep) * pstep; v <= phi; v += pstep) {
        int y = PY(v);
        if (y < pT - S(6) || y > pB) continue;
        HLine(dc, L, R, y, p.grid);
        Text(dc, R + S(8), y - S(7), Fmt(L"%.*f", pdec, v), p.axisText);
    }
    // --- сетка спреда
    double sstep = NiceStep(shi - slo, (sB - sT) / (double)S(40));
    int sdec = std::max(2, StepDecimals(sstep));
    for (double v = std::ceil(slo / sstep) * sstep; d.lower && v <= shi; v += sstep) {
        int y = SY(v);
        if (y < sT - S(6) || y > sB) continue;
        HLine(dc, L, R, y, p.grid);
        double shown = std::fabs(v) < sstep * 1e-6 ? 0.0 : v;
        Text(dc, R + S(8), y - S(7), Pct(shown, sdec), p.axisText);
    }

    // рамки панелей
    HLine(dc, 0, w, T1, p.border);
    HLine(dc, 0, w, bottomY, p.border);
    VLine(dc, R, 0, bottomY, p.border);

    // --- объёмы и свечи
    double volH = (pB - pT) * 0.22;
    int half = std::max(1, (int)(bw * 0.36));
    for (int i = first; i < N; ++i) {
        const Candle& c = d.candles[i];
        bool up = c.c >= c.o;
        int x = X(i);
        if (vmax > 0 && c.v > 0) {
            int vh = std::max(1, (int)(c.v / vmax * volH));
            RECT vr = {x - half, pB - vh, x + half + 1, pB};
            FillRect(dc, &vr, Brush(up ? p.volUp : p.volDown));
        }
    }
    for (int i = first; i < N; ++i) {
        const Candle& c = d.candles[i];
        bool up = c.c >= c.o;
        COLORREF cc = up ? p.up : p.down;
        int x = X(i);
        double hi = c.h > 0 ? c.h : std::max(c.o, c.c), lo = c.l > 0 ? c.l : std::min(c.o, c.c);
        VLine(dc, x, PY(hi), PY(lo) + 1, cc);
        if (bw >= 3) {
            int y0 = PY(std::max(c.o, c.c)), y1 = PY(std::min(c.o, c.c));
            RECT br = {x - half, y0, x + half + 1, std::max(y1, y0 + 1)};
            FillRect(dc, &br, Brush(cc));
        }
    }
    // последняя цена
    {
        const Candle& c = d.candles[N - 1];
        COLORREF cc = c.c >= c.o ? p.up : p.down;
        int y = PY(c.c);
        HLine(dc, L, R, y, cc, PS_DOT);
        AxisLabel(dc, R + 1, w - S(2), y, FmtPrice(c.c), cc, RGB(255, 255, 255));
    }

    // --- легенда цены
    {
        const Candle& c = d.candles[li];
        SelectObject(dc, g_fontBold);
        std::wstring head = d.coin + L"  ·  " + d.candleLeg + L"  ·  " +
                            (d.tfMin >= 60 ? Fmt(L"%d ч", d.tfMin / 60) : Fmt(L"%d мин", d.tfMin));
        Text(dc, S(10), S(9), head, p.text);
        int x = S(10) + Measure(dc, head).cx + S(16);
        SelectObject(dc, g_fontSmall);
        COLORREF vc = c.c >= c.o ? p.up : p.down;
        const std::pair<const wchar_t*, std::wstring> parts[] = {{L"Откр ", FmtPrice(c.o)},
                                                                 {L"Макс ", FmtPrice(c.h)},
                                                                 {L"Мин ", FmtPrice(c.l)},
                                                                 {L"Закр ", FmtPrice(c.c)},
                                                                 {L"Объём ", FmtVol(c.v)}};
        for (auto& pr : parts) {
            int pw = Measure(dc, pr.first).cx, vw = Measure(dc, pr.second).cx;
            if (x + pw + vw > R - S(8)) break;  // узкий график — остальное не помещается
            Text(dc, x, S(11), pr.first, p.muted);
            x += pw;
            Text(dc, x, S(11), pr.second, vc);
            x += vw + S(12);
        }
        if (hov >= 0) {
            Text(dc, x + S(6), S(11), FmtTime(c.t, true), p.muted);
        } else {
            const std::wstring tip = L"колесо мыши — масштаб, двойной клик — весь график";
            if (x + Measure(dc, tip).cx + S(12) < R - S(8)) Text(dc, R - S(8), S(11), tip, p.muted, TA_RIGHT | TA_TOP);
        }
    }

    // --- спред: ноль, заливка, линия
    // В режиме «по стакану» точки, посчитанные по закрытию свечей (до начала записи стакана), рисуются бледно.
    int zeroY = std::max(sT, std::min(sB, SY(0)));
    if (d.lower) HLine(dc, L, R, SY(0), p.zero, PS_DOT);
    if (d.lower && haveSpread)
        for (const auto& lv : d.levels) HLine(dc, L, R, SY(lv.v), lv.color, PS_DASH);
    auto pale = [&](int i) { return d.bookMode && !(i < (int)d.spreadBook.size() && d.spreadBook[i]); };
    struct Seg {
        std::vector<POINT> pts;
        bool pale = false;
    };
    std::vector<Seg> segs(1);
    int junction = -1;  // первая точка «по стакану», перед которой видны точки «по свечам»
    bool sawPale = false;
    for (int i = first; i < N && i < (int)spread.size(); ++i) {
        if (std::isnan(spread[i])) {
            if (!segs.back().pts.empty()) segs.emplace_back();
            continue;
        }
        POINT pt = {X(i), SY(spread[i])};
        bool pl = pale(i);
        if (pl) sawPale = true;
        else if (d.bookMode && sawPale && junction < 0) junction = i;
        if (segs.back().pts.empty()) {
            segs.back().pale = pl;
        } else if (segs.back().pale != pl) {  // смена источника: новый отрезок продолжает линию без разрыва
            POINT prev = segs.back().pts.back();
            segs.push_back({{prev}, pl});
        }
        segs.back().pts.push_back(pt);
    }
    HBRUSH fu = CreateSolidBrush(p.fillUp), fd = CreateSolidBrush(p.fillDown);
    HBRUSH fuP = CreateSolidBrush(Blend(p.fillUp, p.bg, 0.45)), fdP = CreateSolidBrush(Blend(p.fillDown, p.bg, 0.45));
    HPEN lp = CreatePen(PS_SOLID, S(2), p.line);
    HPEN lpP = CreatePen(PS_SOLID, S(2), Blend(p.line, p.bg, 0.38));
    for (auto& seg : segs) {
        if (seg.pts.size() < 2) continue;
        std::vector<POINT> poly = seg.pts;
        poly.push_back({seg.pts.back().x, zeroY});
        poly.push_back({seg.pts.front().x, zeroY});
        SelectObject(dc, GetStockObject(NULL_PEN));
        int saved = SaveDC(dc);
        IntersectClipRect(dc, L, sT - S(30), barsR + 1, zeroY);
        SelectObject(dc, seg.pale ? fuP : fu);
        Polygon(dc, poly.data(), (int)poly.size());
        RestoreDC(dc, saved);
        saved = SaveDC(dc);
        IntersectClipRect(dc, L, zeroY, barsR + 1, sB + 1);
        SelectObject(dc, seg.pale ? fdP : fd);
        Polygon(dc, poly.data(), (int)poly.size());
        RestoreDC(dc, saved);
    }
    HGDIOBJ olp = SelectObject(dc, lp);
    for (auto& seg : segs) {
        SelectObject(dc, seg.pale ? lpP : lp);
        if (seg.pts.size() >= 2) Polyline(dc, seg.pts.data(), (int)seg.pts.size());
        else if (seg.pts.size() == 1)
            Ellipse(dc, seg.pts[0].x - 2, seg.pts[0].y - 2, seg.pts[0].x + 2, seg.pts[0].y + 2);
    }
    SelectObject(dc, olp);

    // граница «по свечам | по стакану»
    SelectObject(dc, g_fontSmall);
    std::vector<RECT> placed;  // занятые места для подписей
    auto busy = [&](const RECT& r) {
        for (auto& q : placed)
            if (r.left < q.right + S(2) && r.right + S(2) > q.left && r.top < q.bottom && r.bottom > q.top) return true;
        return false;
    };
    // отметки (вход / выход): вертикальная линия через обе панели и подпись вверху нижней панели
    for (const auto& m : d.marks) {
        int idx = -1;
        for (int i = N - 1; i >= 0; --i)
            if (d.candles[i].t <= m.t) {
                idx = i;
                break;
            }
        if (idx < first || m.t - d.candles[idx].t > d.tfMin * 60.0 * 2) continue;  // вне видимой части
        int x = X(idx);
        VLine(dc, x, 0, bottomY, m.color, PS_DASH);
        if (!d.lower) continue;
        SIZE sz = Measure(dc, m.text);
        RECT r = {x + S(4), sT - S(4), x + S(4) + sz.cx + S(10), sT - S(4) + sz.cy + S(2)};
        if (r.right > barsR) OffsetRect(&r, -(r.right - r.left) - S(8), 0);
        for (int k = 0; k < 4 && busy(r); ++k) OffsetRect(&r, 0, sz.cy + S(6));
        Box(dc, r, m.color, S(4));
        Text(dc, (r.left + r.right) / 2, r.top + S(1), m.text, RGB(255, 255, 255), TA_CENTER | TA_TOP);
        placed.push_back(r);
    }
    if (junction >= 0 && d.junctionLabels) {
        int x = X(junction);
        VLine(dc, x, sT - S(4), sB, p.muted, PS_DOT);
        const std::wstring lt = L"← по свечам", rt = L"по стакану →";
        SIZE a = Measure(dc, lt), b = Measure(dc, rt);
        int y = sT - S(2);
        if (x - S(6) - a.cx > L) {
            Text(dc, x - S(6), y, lt, p.muted, TA_RIGHT | TA_TOP);
            placed.push_back({x - S(6) - a.cx, y, x - S(6), y + a.cy});
        }
        if (x + S(6) + b.cx < barsR) {
            Text(dc, x + S(6), y, rt, p.text, TA_LEFT | TA_TOP);
            placed.push_back({x + S(6), y, x + S(6) + b.cx, y + b.cy});
        }
    }

    // --- подписи пиков (локальные максимумы и минимумы)
    if (haveSpread) {
        int k = std::max(2, vis / 40);
        auto overlaps = [&](const RECT& r) {
            for (auto& q : placed)
                if (r.left < q.right + S(2) && r.right + S(2) > q.left && r.top < q.bottom && r.bottom > q.top)
                    return true;
            return false;
        };
        int sN = std::min(N, (int)spread.size());
        for (int i = first; i < sN; ++i) {
            double v = spread[i];
            if (std::isnan(v)) continue;
            bool isH = true, isL = true;
            int cnt = 0;
            for (int j = std::max(first, i - k); j <= std::min(sN - 1, i + k); ++j) {
                if (j == i || std::isnan(spread[j])) continue;
                double u = spread[j];
                ++cnt;
                if (j < i ? u >= v : u > v) isH = false;
                if (j < i ? u <= v : u < v) isL = false;
            }
            if (cnt < k || (!isH && !isL)) continue;
            std::wstring s = Pct(v, d.labelDec);
            SIZE sz = Measure(dc, s);
            int x = X(i), y = SY(v);
            int bwid = sz.cx + S(10), bh = sz.cy + S(2);
            RECT r;
            if (isH) r = {x - bwid / 2, y - S(6) - bh, x + bwid / 2, y - S(6)};
            else r = {x - bwid / 2, y + S(6), x + bwid / 2, y + S(6) + bh};
            if (r.left < L) OffsetRect(&r, L - r.left, 0);
            if (r.right > barsR) OffsetRect(&r, barsR - r.right, 0);
            if (overlaps(r)) continue;
            placed.push_back(r);
            COLORREF bg = isH ? p.hiLabel : p.loLabel;
            Box(dc, r, bg, S(4));
            POINT tri[3];
            if (isH) {
                tri[0] = POINT{x - S(4), r.bottom - 1};
                tri[1] = POINT{x + S(4), r.bottom - 1};
                tri[2] = POINT{x, r.bottom + S(4)};
            } else {
                tri[0] = POINT{x - S(4), r.top + 1};
                tri[1] = POINT{x + S(4), r.top + 1};
                tri[2] = POINT{x, r.top - S(4)};
            }
            HBRUSH tb = CreateSolidBrush(bg);
            HGDIOBJ ob = SelectObject(dc, tb);
            SelectObject(dc, GetStockObject(NULL_PEN));
            Polygon(dc, tri, 3);
            SelectObject(dc, ob);
            DeleteObject(tb);
            Text(dc, (r.left + r.right) / 2, r.top + S(1), s, RGB(255, 255, 255), TA_CENTER | TA_TOP);
        }
    }

    // последнее значение спреда на оси
    double lastSpread = NAN;
    for (int i = std::min(N, (int)spread.size()) - 1; i >= first; --i)
        if (!std::isnan(spread[i])) {
            lastSpread = spread[i];
            break;
        }
    if (d.bookMode && !std::isnan(d.liveSpread)) lastSpread = d.liveSpread;  // тот же «сейчас», что и в легенде
    if (d.lower && !std::isnan(lastSpread)) {
        int y = std::max(sT, std::min(sB, SY(lastSpread)));
        HLine(dc, L, R, y, Blend(p.line, p.bg, 0.5), PS_DOT);
        AxisLabel(dc, R + 1, w - S(2), y, Pct(lastSpread, d.labelDec + 1), p.curLabel, RGB(255, 255, 255));
    }
    // подписи уровней: на оси справа, а если там уже подпись текущего значения — внутри графика у правого края
    if (d.lower && haveSpread)
        for (const auto& lv : d.levels) {
            int y = std::max(sT, std::min(sB, SY(lv.v)));
            int cur = std::isnan(lastSpread) ? -100000 : SY(lastSpread);
            if (std::abs(y - cur) > S(16)) {
                AxisLabel(dc, R + 1, w - S(2), y, Pct(lv.v, 2), lv.color, RGB(20, 20, 20));
            }
            SIZE sz = Measure(dc, lv.text);
            RECT r = {L + S(6), y - sz.cy - S(3), L + S(6) + sz.cx + S(10), y - S(1)};
            Box(dc, r, lv.color, S(4));
            Text(dc, r.left + S(5), r.top, lv.text, RGB(20, 20, 20));
        }

    // --- плашки «купить / продать» справа
    auto priceText = [](double v) { return v > 0 ? FmtPrice(v) : std::wstring(L"—"); };
    if (boxes) {
        SelectObject(dc, g_fontBold);
        int bx0 = margin ? barsR + S(12) : R - boxW - S(8), bx1 = margin ? R - S(6) : R - S(8);
        int lineH = Measure(dc, L"Ag").cy;
        int bh = lineH * 2 + S(10);
        int cy = (sT + sB) / 2;
        RECT buy = {bx0, cy - bh - S(3), bx1, cy - S(3)};
        RECT sell = {bx0, cy + S(3), bx1, cy + S(3) + bh};
        Box(dc, buy, p.buyBg, S(6));
        Box(dc, sell, p.sellBg, S(6));
        int cx = (bx0 + bx1) / 2;
        Text(dc, cx, buy.top + S(5), d.buyLeg, p.buyFg, TA_CENTER | TA_TOP);
        Text(dc, cx, buy.top + S(5) + lineH, d.buyWord + L"  " + priceText(d.buyPrice), p.buyFg, TA_CENTER | TA_TOP);
        Text(dc, cx, sell.top + S(5), d.sellWord + L"  " + priceText(d.sellPrice), p.sellFg, TA_CENTER | TA_TOP);
        Text(dc, cx, sell.top + S(5) + lineH, d.sellLeg, p.sellFg, TA_CENTER | TA_TOP);
    }

    // --- легенда спреда
    if (d.lower) {
        SelectObject(dc, g_fontBold);
        std::wstring head = d.lowerName + L"  ·  " + d.spreadTitle;
        Text(dc, S(10), T1 + S(9), head, p.text);
        int x = S(10) + Measure(dc, head).cx + S(16);
        SelectObject(dc, g_fontSmall);
        double sv = (li < (int)spread.size()) ? spread[li] : NAN;
        int vdec = d.labelDec + 1;
        // в режиме «по стакану» без наведения показываем только текущее значение — чтобы не было двух разных чисел
        if (!std::isnan(sv) && (hov >= 0 || (!d.bookMode && !d.lastLabel.empty()))) {
            std::wstring a = hov >= 0 ? L"на свече " : d.lastLabel;
            Text(dc, x, T1 + S(11), a, p.muted);
            x += Measure(dc, a).cx;
            std::wstring b = Pct(sv, vdec);
            Text(dc, x, T1 + S(11), b, sv >= 0 ? p.up : p.down);
            x += Measure(dc, b).cx;
            if (d.bookMode) {
                std::wstring c = pale(li) ? L" (по свечам)" : L" (по стакану)";
                Text(dc, x, T1 + S(11), c, p.muted);
                x += Measure(dc, c).cx;
            }
            x += S(14);
        }
        if (!std::isnan(d.liveSpread)) {
            const std::wstring& a = d.liveLabel;
            Text(dc, x, T1 + S(11), a, p.muted);
            x += Measure(dc, a).cx;
            std::wstring b = Pct(d.liveSpread, vdec);
            Text(dc, x, T1 + S(11), b, d.liveSpread >= 0 ? p.up : p.down);
            x += Measure(dc, b).cx + S(14);
        }
        if (!d.note.empty() && x < R - S(40)) {  // не помещается — обрезаем многоточием
            RECT nr = {x, T1 + S(11), R - S(8), T1 + S(11) + Measure(dc, L"Ag").cy};
            SetTextColor(dc, p.muted);
            SetTextAlign(dc, TA_LEFT | TA_TOP);
            DrawTextW(dc, d.note.c_str(), -1, &nr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
    }

    // --- перекрестие
    if (hov >= 0) {
        int x = X(hov);
        VLine(dc, x, 0, bottomY, p.cross, PS_DOT);
        SelectObject(dc, g_fontSmall);
        int y = st->my;
        if (y > pT && y < pB) {
            HLine(dc, L, R, y, p.cross, PS_DOT);
            double v = plo + (double)(pB - y) / (pB - pT) * (phi - plo);
            AxisLabel(dc, R + 1, w - S(2), y, FmtPrice(v), p.crossBox, RGB(255, 255, 255));
        } else if (y > sT && y < sB) {
            HLine(dc, L, R, y, p.cross, PS_DOT);
            double v = slo + (double)(sB - y) / (sB - sT) * (shi - slo);
            AxisLabel(dc, R + 1, w - S(2), y, Pct(v, d.labelDec + 1), p.crossBox, RGB(255, 255, 255));
        }
        std::wstring ts = FmtTime(d.candles[hov].t, true);
        SIZE sz = Measure(dc, ts);
        RECT tr = {x - sz.cx / 2 - S(6), bottomY + S(3), x + sz.cx / 2 + S(6), bottomY + S(3) + sz.cy + S(4)};
        Box(dc, tr, p.crossBox, S(4));
        Text(dc, x, tr.top + S(2), ts, RGB(255, 255, 255), TA_CENTER | TA_TOP);
    }

    DeleteObject(fu);
    DeleteObject(fd);
    DeleteObject(fuP);
    DeleteObject(fdP);
    DeleteObject(lp);
    DeleteObject(lpP);
    BitBlt(out, 0, 0, w, h, dc, 0, 0, SRCCOPY);
    SelectObject(dc, ofont);
    SelectObject(dc, obmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    State* st = (State*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_CREATE:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR) new State());
            return 0;
        case WM_DESTROY:
            delete st;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            Paint(hwnd, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (st) {
                st->mx = GET_X_LPARAM(lp);
                st->my = GET_Y_LPARAM(lp);
                if (!st->tracking) {
                    TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&t);
                    st->tracking = true;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSELEAVE:
            if (st) {
                st->mx = st->my = -1;
                st->tracking = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN:
            SetFocus(hwnd);
            return 0;
        case WM_LBUTTONDBLCLK:
            if (st) {
                st->vis = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (st) {
                int N = (int)st->d.candles.size();
                if (N > 0) {
                    int vis = st->vis <= 0 ? N : st->vis;
                    if (GET_WHEEL_DELTA_WPARAM(wp) > 0) vis = std::max(std::min(N, 20), (int)(vis * 0.8));
                    else vis = std::min(N, (int)(vis * 1.25) + 1);
                    st->vis = vis >= N ? 0 : vis;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        case WM_GETDLGCODE:
            return DLGC_WANTARROWS;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

HWND MakePairChart(HWND parent, int id) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.style = CS_DBLCLKS;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
        wc.lpfnWndProc = Proc;
        wc.lpszClassName = L"SkPairChart";
        RegisterClassW(&wc);
        registered = true;
    }
    return CreateWindowExW(0, L"SkPairChart", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, parent, (HMENU)(INT_PTR)id,
                           GetModuleHandleW(nullptr), nullptr);
}

void PairChartSet(HWND chart, const PairChartData& data) {
    State* st = (State*)GetWindowLongPtrW(chart, GWLP_USERDATA);
    if (!st) return;
    if (st->d.viewKey != data.viewKey) st->vis = 0;
    st->d = data;
    InvalidateRect(chart, nullptr, FALSE);
}
