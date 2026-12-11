#include "ui.h"

#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <climits>
#include <cstdarg>
#include <ctime>
#include <cwchar>
#include <map>

int g_dpi = 96;
HFONT g_font, g_fontBold, g_fontTitle, g_fontSmall, g_fontBig, g_fontMono;
std::wstring g_iniPath;
std::wstring g_exeDir;
static int g_editH = 20;

static const wchar_t* P_KIND = L"sk.kind";
static const wchar_t* P_ON = L"sk.on";
static const wchar_t* P_FG = L"sk.fg";
static const wchar_t* P_BG = L"sk.bg";
static const wchar_t* P_FRAME = L"sk.frame";
static const wchar_t* P_MODEL = L"sk.model";
static const wchar_t* P_SEL = L"sk.sel";
static const wchar_t* P_DOT = L"sk.dot";

// ---------------------------------------------------------------- базовое
static HFONT MakeFont(int px, int weight, const wchar_t* face) {
    LOGFONTW lf{};
    lf.lfHeight = -S(px);
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, face);
    return CreateFontIndirectW(&lf);
}

void UiInit() {
    HDC sdc = GetDC(nullptr);
    g_dpi = GetDeviceCaps(sdc, LOGPIXELSY);
    ReleaseDC(nullptr, sdc);
    if (g_dpi < 96) g_dpi = 96;

    g_font = MakeFont(14, FW_NORMAL, L"Segoe UI");
    g_fontBold = MakeFont(14, FW_SEMIBOLD, L"Segoe UI");
    g_fontTitle = MakeFont(22, FW_SEMIBOLD, L"Segoe UI");
    g_fontSmall = MakeFont(12, FW_NORMAL, L"Segoe UI");
    g_fontBig = MakeFont(18, FW_BOLD, L"Segoe UI");
    g_fontMono = MakeFont(13, FW_NORMAL, L"Consolas");

    HDC dc = GetDC(nullptr);
    HGDIOBJ old = SelectObject(dc, g_font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(nullptr, dc);
    g_editH = tm.tmHeight + S(2);
}

HBRUSH Brush(COLORREF c) {
    static std::map<COLORREF, HBRUSH> cache;
    auto it = cache.find(c);
    if (it != cache.end()) return it->second;
    HBRUSH b = CreateSolidBrush(c);
    cache[c] = b;
    return b;
}

std::wstring W(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string U8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring Fmt(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(buf, 2048, fmt, ap);
    va_end(ap);
    return buf;
}

std::wstring FmtPrice(double p) {
    if (!(p > 0)) return L"—";
    if (p >= 1000) return Fmt(L"%.2f", p);
    if (p >= 1) return Fmt(L"%.4f", p);
    if (p >= 0.01) return Fmt(L"%.5f", p);
    if (p >= 0.0001) return Fmt(L"%.7f", p);
    return Fmt(L"%.9f", p);
}

std::wstring FmtVol(double v) {
    if (v >= 1e9) return Fmt(L"%.2f млрд", v / 1e9);
    if (v >= 1e6) return Fmt(L"%.2f млн", v / 1e6);
    if (v >= 1e3) return Fmt(L"%.0f тыс", v / 1e3);
    return Fmt(L"%.0f", v);
}

std::wstring FmtDuration(double sec) {
    long long s = (long long)sec;
    if (s < 0) s = 0;
    if (s < 60) return Fmt(L"%lld с", s);
    if (s < 3600) return Fmt(L"%lld мин %lld с", s / 60, s % 60);
    if (s < 86400) return Fmt(L"%lld ч %lld мин", s / 3600, (s % 3600) / 60);
    return Fmt(L"%lld д %lld ч", s / 86400, (s % 86400) / 3600);
}

std::wstring FmtTime(double unixSec, bool withDate) {
    time_t tt = (time_t)unixSec;
    struct tm tmv {};
    localtime_s(&tmv, &tt);
    wchar_t buf[64];
    wcsftime(buf, 64, withDate ? L"%d.%m %H:%M" : L"%H:%M:%S", &tmv);
    return buf;
}

std::wstring GetText(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(n, L'\0');
    if (n > 0) GetWindowTextW(h, &s[0], n + 1);
    return s;
}

double GetNum(HWND h, double def) {
    std::wstring s = GetText(h);
    for (auto& c : s)
        if (c == L',') c = L'.';
    s.erase(std::remove(s.begin(), s.end(), L' '), s.end());
    if (s.empty()) return def;
    wchar_t* end = nullptr;
    double v = wcstod(s.c_str(), &end);
    if (end == s.c_str()) return def;
    return v;
}

void SetText(HWND h, const std::wstring& s) {
    if (GetText(h) != s) SetWindowTextW(h, s.c_str());
}

// ---------------------------------------------------------------- создание элементов
static HINSTANCE Inst() { return GetModuleHandleW(nullptr); }

HWND MakeLabel(HWND parent, const wchar_t* text, COLORREF fg, HFONT font, int id, bool wrap) {
    DWORD style = WS_CHILD | WS_VISIBLE | SS_NOPREFIX | SS_LEFT;
    if (!wrap) style |= SS_CENTERIMAGE | SS_ENDELLIPSIS;
    HWND h = CreateWindowExW(0, L"STATIC", text, style, 0, 0, 10, 10, parent, (HMENU)(INT_PTR)id, Inst(), nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)(font ? font : g_font), TRUE);
    SetLabelColor(h, fg);
    return h;
}

void SetLabelColor(HWND h, COLORREF c) {
    SetPropW(h, P_FG, (HANDLE)(INT_PTR)(c + 1));
    InvalidateRect(h, nullptr, TRUE);
}

HWND MakeEdit(HWND parent, int id, const wchar_t* text) {
    HWND h = CreateWindowExW(0, L"EDIT", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 10, 10,
                             parent, (HMENU)(INT_PTR)id, Inst(), nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    SendMessageW(h, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    SetPropW(h, P_FRAME, (HANDLE)1);
    return h;
}

HWND MakeButton(HWND parent, int id, const wchar_t* text, BtnKind kind) {
    HWND h = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10,
                             parent, (HMENU)(INT_PTR)id, Inst(), nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)(kind == BTN_NAV ? g_font : g_fontBold), TRUE);
    SetPropW(h, P_KIND, (HANDLE)(INT_PTR)kind);
    return h;
}

HWND MakeToggle(HWND parent, int id, const wchar_t* text, bool on) {
    HWND h = MakeButton(parent, id, text, BTN_TOGGLE);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    SetOn(h, on);
    return h;
}

HWND MakeCombo(HWND parent, int id) {
    HWND h = CreateWindowExW(0, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
                             0, 0, 10, S(300), parent, (HMENU)(INT_PTR)id, Inst(), nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    SetWindowTheme(h, L"DarkMode_CFD", nullptr);
    SendMessageW(h, CB_SETITEMHEIGHT, (WPARAM)-1, S(22));
    SendMessageW(h, CB_SETITEMHEIGHT, 0, S(22));
    return h;
}

HWND MakeMemo(HWND parent, int id) {
    HWND h = CreateWindowExW(0, L"EDIT", L"",
                             WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 0, 0, 10,
                             10, parent, (HMENU)(INT_PTR)id, Inst(), nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    SetWindowTheme(h, L"DarkMode_Explorer", nullptr);
    SendMessageW(h, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(S(10), S(10)));
    return h;
}

void SetButtonKind(HWND h, BtnKind kind) {
    SetPropW(h, P_KIND, (HANDLE)(INT_PTR)kind);
    InvalidateRect(h, nullptr, TRUE);
}

void SetNavState(HWND h, bool selected, bool dot) {
    bool oldSel = GetPropW(h, P_SEL) != nullptr, oldDot = GetPropW(h, P_DOT) != nullptr;
    if (selected) SetPropW(h, P_SEL, (HANDLE)1);
    else RemovePropW(h, P_SEL);
    if (dot) SetPropW(h, P_DOT, (HANDLE)1);
    else RemovePropW(h, P_DOT);
    if (oldSel != selected || oldDot != dot) InvalidateRect(h, nullptr, TRUE);
}

int ButtonKind(HWND h) { return (int)(INT_PTR)GetPropW(h, P_KIND); }

void SetCtlBg(HWND h, COLORREF bg) { SetPropW(h, P_BG, (HANDLE)(INT_PTR)(bg + 1)); }

bool IsOn(HWND h) { return GetPropW(h, P_ON) != nullptr; }

void SetOn(HWND h, bool on) {
    if (on) SetPropW(h, P_ON, (HANDLE)1);
    else RemovePropW(h, P_ON);
    InvalidateRect(h, nullptr, TRUE);
}

// ---------------------------------------------------------------- рисование
static void RoundFill(HDC dc, RECT r, COLORREF fill, COLORREF line, int radius) {
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = CreatePen(PS_SOLID, 1, line == col::none ? fill : line);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}

static COLORREF Darker(COLORREF c, double k) {
    return RGB((int)(GetRValue(c) * k), (int)(GetGValue(c) * k), (int)(GetBValue(c) * k));
}

bool DrawOwnerButton(const DRAWITEMSTRUCT* dis) {
    if (dis->CtlType != ODT_BUTTON) return false;
    HWND h = dis->hwndItem;
    int kind = (int)(INT_PTR)GetPropW(h, P_KIND);
    if (!kind) return false;
    HDC dc = dis->hDC;
    RECT r = dis->rcItem;
    bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    HANDLE pbg = GetPropW(h, P_BG);
    COLORREF parentBg = pbg ? (COLORREF)((INT_PTR)pbg - 1) : col::bg;
    FillRect(dc, &r, Brush(parentBg));
    SetBkMode(dc, TRANSPARENT);
    HFONT font = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
    HGDIOBJ of = SelectObject(dc, font ? font : g_font);
    std::wstring text = GetText(h);

    if (kind == BTN_PRIMARY || kind == BTN_DANGER || kind == BTN_NORMAL) {
        COLORREF fill = kind == BTN_PRIMARY ? col::accent : kind == BTN_DANGER ? col::red : col::input;
        COLORREF line = kind == BTN_NORMAL ? col::border : col::none;
        if (pressed) fill = Darker(fill, 0.8);
        if (disabled) fill = Darker(fill, 0.6);
        RoundFill(dc, r, fill, line, S(8));
        SetTextColor(dc, disabled ? col::muted : (kind == BTN_NORMAL ? col::text : RGB(255, 255, 255)));
        DrawTextW(dc, text.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else if (kind == BTN_TOGGLE) {
        bool on = IsOn(h);
        int bs = S(18);
        RECT box = {r.left, r.top + (r.bottom - r.top - bs) / 2, r.left + bs, 0};
        box.bottom = box.top + bs;
        RoundFill(dc, box, on ? col::accent : col::input, on ? col::accent : col::border, S(5));
        if (on) {
            HPEN pen = CreatePen(PS_SOLID, S(2), RGB(255, 255, 255));
            HGDIOBJ op = SelectObject(dc, pen);
            MoveToEx(dc, box.left + S(4), box.top + S(9), nullptr);
            LineTo(dc, box.left + S(8), box.top + S(13));
            LineTo(dc, box.left + S(14), box.top + S(5));
            SelectObject(dc, op);
            DeleteObject(pen);
        }
        RECT tr = r;
        tr.left = box.right + S(8);
        SetTextColor(dc, on ? col::text : col::muted);
        DrawTextW(dc, text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (dis->itemState & ODS_FOCUS) {
            RECT fr = box;
            InflateRect(&fr, S(2), S(2));
            HBRUSH nb = (HBRUSH)GetStockObject(NULL_BRUSH);
            HPEN pen = CreatePen(PS_SOLID, 1, col::accent);
            HGDIOBJ ob = SelectObject(dc, nb), op = SelectObject(dc, pen);
            RoundRect(dc, fr.left, fr.top, fr.right, fr.bottom, S(7), S(7));
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(pen);
        }
    } else if (kind == BTN_NAV) {
        bool sel = GetPropW(h, P_SEL) != nullptr;
        RECT br = r;
        InflateRect(&br, -S(8), -S(2));
        if (sel || pressed) RoundFill(dc, br, sel ? col::panel : col::bg, col::none, S(8));
        if (sel) {
            RECT bar = {br.left, br.top + S(8), br.left + S(3), br.bottom - S(8)};
            FillRect(dc, &bar, Brush(col::accent));
        }
        RECT tr = br;
        tr.left += S(16);
        SetTextColor(dc, sel ? col::text : col::muted);
        SelectObject(dc, sel ? g_fontBold : g_font);
        DrawTextW(dc, text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (GetPropW(h, P_DOT)) {
            int d = S(8);
            int cx = br.right - S(16), cy = (br.top + br.bottom) / 2;
            HBRUSH gb = CreateSolidBrush(col::green);
            HPEN gp = CreatePen(PS_SOLID, 1, col::green);
            HGDIOBJ ob = SelectObject(dc, gb), op = SelectObject(dc, gp);
            Ellipse(dc, cx - d / 2, cy - d / 2, cx + d / 2, cy + d / 2);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(gb);
            DeleteObject(gp);
        }
    }
    SelectObject(dc, of);
    return true;
}

static bool IsClass(HWND h, const wchar_t* cls) {
    wchar_t buf[64];
    GetClassNameW(h, buf, 64);
    return _wcsicmp(buf, cls) == 0;
}

bool HandleCtlColor(UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) {
    HDC dc = (HDC)wp;
    HWND ctl = (HWND)lp;
    switch (msg) {
        case WM_CTLCOLORSTATIC: {
            if (IsClass(ctl, L"Edit")) {  // многострочный текст только для чтения
                SetTextColor(dc, col::text);
                SetBkColor(dc, col::panel);
                result = (LRESULT)Brush(col::panel);
                return true;
            }
            HANDLE fg = GetPropW(ctl, P_FG), bg = GetPropW(ctl, P_BG);
            COLORREF b = bg ? (COLORREF)((INT_PTR)bg - 1) : col::bg;
            SetTextColor(dc, fg ? (COLORREF)((INT_PTR)fg - 1) : col::text);
            SetBkColor(dc, b);
            result = (LRESULT)Brush(b);
            return true;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            SetTextColor(dc, col::text);
            SetBkColor(dc, col::input);
            result = (LRESULT)Brush(col::input);
            return true;
        case WM_CTLCOLORBTN:
            result = (LRESULT)Brush(col::bg);
            return true;
    }
    return false;
}

void PaintEditFrames(HWND page, HDC dc) {
    HWND focus = GetFocus();
    for (HWND c = GetWindow(page, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        if (!GetPropW(c, P_FRAME) || !IsWindowVisible(c)) continue;
        RECT r;
        GetWindowRect(c, &r);
        MapWindowPoints(nullptr, page, (POINT*)&r, 2);
        InflateRect(&r, S(6), S(4));
        RoundFill(dc, r, col::input, c == focus ? col::accent : col::border, S(8));
    }
}

int TextWidth(HWND h) {
    std::wstring s = GetText(h);
    HFONT f = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
    HDC dc = GetDC(h);
    HGDIOBJ o = SelectObject(dc, f ? f : g_font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
    SelectObject(dc, o);
    ReleaseDC(h, dc);
    return sz.cx;
}

// ---------------------------------------------------------------- раскладка
Flow::Flow(int left, int top, int right, int rowHeight, int gapPx)
    : x0(left), x(left), y(top), maxX(right), rowH(rowHeight ? rowHeight : S(30)), gap(gapPx ? gapPx : S(8)) {}

void Flow::NewLine() {
    x = x0;
    y += rowH + S(6);
}

static int AutoWidth(HWND h) {
    int kind = (int)(INT_PTR)GetPropW(h, P_KIND);
    int tw = TextWidth(h);
    if (kind == BTN_TOGGLE) return tw + S(30);
    if (kind) return tw + S(36);
    return tw + S(2);
}

void Flow::KeepTogether(const std::vector<HWND>& group) {
    int total = 0;
    for (HWND h : group) total += AutoWidth(h) + gap;
    if (x > x0 && x + total - gap > maxX) NewLine();
}

void Flow::Add(HWND h, int w, int extraGap) {
    if (w < 0) w = AutoWidth(h);
    if (x + w > maxX && x > x0) NewLine();
    if (GetPropW(h, P_FRAME)) {
        MoveWindow(h, x + S(7), y + (rowH - g_editH) / 2, w - S(14), g_editH, TRUE);
    } else if (IsClass(h, WC_COMBOBOXW)) {
        SetWindowPos(h, nullptr, x, y, w, S(300), SWP_NOZORDER);
        RECT rc;
        GetWindowRect(h, &rc);
        int ch = rc.bottom - rc.top;
        SetWindowPos(h, nullptr, x, y + (rowH - ch) / 2, w, S(300), SWP_NOZORDER);
    } else {
        MoveWindow(h, x, y, w, rowH, TRUE);
    }
    x += w + gap + extraGap;
}

// ---------------------------------------------------------------- таблица
ListModel* GetModel(HWND list) { return (ListModel*)GetPropW(list, P_MODEL); }

static LRESULT CALLBACK ListSubclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_SIZE) {
        LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
        ListModel* m = GetModel(hwnd);
        if (m && !m->colW.empty()) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            int avail = rc.right - GetSystemMetrics(SM_CXVSCROLL) - 2;
            int sum = 0;
            for (int w : m->colW) sum += w;
            if (avail > S(100) && sum > 0)
                for (size_t i = 0; i < m->colW.size(); ++i)
                    ListView_SetColumnWidth(hwnd, (int)i, std::max(S(40), (int)((long long)m->colW[i] * avail / sum)));
        }
        return r;
    }
    if (msg == WM_NOTIFY) {
        NMHDR* nm = (NMHDR*)lp;
        HWND hdr = ListView_GetHeader(hwnd);
        if (nm->hwndFrom == hdr && nm->code == NM_CUSTOMDRAW) {
            NMCUSTOMDRAW* cd = (NMCUSTOMDRAW*)lp;
            switch (cd->dwDrawStage) {
                case CDDS_PREPAINT:
                    return CDRF_NOTIFYITEMDRAW | CDRF_NOTIFYPOSTPAINT;
                case CDDS_ITEMPREPAINT: {
                    RECT r = cd->rc;
                    FillRect(cd->hdc, &r, Brush(col::input));
                    RECT sep = {r.right - 1, r.top + S(5), r.right, r.bottom - S(5)};
                    FillRect(cd->hdc, &sep, Brush(col::border));
                    wchar_t buf[128] = {};
                    HDITEMW it{};
                    it.mask = HDI_TEXT | HDI_FORMAT;
                    it.pszText = buf;
                    it.cchTextMax = 127;
                    Header_GetItem(hdr, (int)cd->dwItemSpec, &it);
                    std::wstring t = buf;
                    ListModel* m = GetModel(hwnd);
                    if (m && m->sortCol == (int)cd->dwItemSpec) t += m->sortDesc ? L" ▼" : L" ▲";
                    SetBkMode(cd->hdc, TRANSPARENT);
                    SetTextColor(cd->hdc, col::muted);
                    HGDIOBJ of = SelectObject(cd->hdc, g_fontBold);
                    RECT tr = r;
                    tr.left += S(8);
                    tr.right -= S(8);
                    DrawTextW(cd->hdc, t.c_str(), -1, &tr,
                              DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | ((it.fmt & HDF_RIGHT) ? DT_RIGHT : DT_LEFT));
                    SelectObject(cd->hdc, of);
                    return CDRF_SKIPDEFAULT;
                }
                case CDDS_POSTPAINT: {
                    int n = Header_GetItemCount(hdr);
                    RECT last{};
                    if (n > 0) Header_GetItemRect(hdr, n - 1, &last);
                    RECT cr;
                    GetClientRect(hdr, &cr);
                    cr.left = last.right;
                    FillRect(cd->hdc, &cr, Brush(col::input));
                    return CDRF_DODEFAULT;
                }
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

HWND MakeList(HWND parent, int id, const std::vector<ListColumn>& cols, ListModel* model) {
    HWND h = CreateWindowExW(0, WC_LISTVIEWW, L"",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS |
                                 LVS_SINGLESEL,
                             0, 0, 10, 10, parent, (HMENU)(INT_PTR)id, Inst(), nullptr);
    ListView_SetExtendedListViewStyle(h, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    SetWindowTheme(h, L"DarkMode_Explorer", nullptr);
    SetWindowTheme(ListView_GetHeader(h), L"DarkMode_ItemsView", nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    ListView_SetBkColor(h, col::panel);
    ListView_SetTextBkColor(h, col::panel);
    ListView_SetTextColor(h, col::text);
    HIMAGELIST il = ImageList_Create(1, S(26), ILC_COLOR32, 1, 1);
    ListView_SetImageList(h, il, LVSIL_SMALL);
    for (size_t i = 0; i < cols.size(); ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.fmt = cols[i].right ? LVCFMT_RIGHT : LVCFMT_LEFT;
        c.cx = S(cols[i].width);
        c.pszText = (LPWSTR)cols[i].title;
        ListView_InsertColumn(h, (int)i, &c);
        model->colW.push_back(S(cols[i].width));
    }
    SetPropW(h, P_MODEL, (HANDLE)model);
    SetWindowSubclass(h, ListSubclass, 1, 0);
    return h;
}

void ListApply(HWND list) {
    ListModel* m = GetModel(list);
    if (!m) return;
    m->applying = true;
    if (m->sortCol >= 0) {
        int c = m->sortCol;
        bool desc = m->sortDesc;
        auto less = [c](const ListRow& a, const ListRow& b) {
            double x = c < (int)a.sort.size() ? a.sort[c] : NAN;
            double y = c < (int)b.sort.size() ? b.sort[c] : NAN;
            if (!std::isnan(x) && !std::isnan(y)) return x < y;
            const std::wstring& sa = c < (int)a.cells.size() ? a.cells[c] : std::wstring();
            const std::wstring& sb = c < (int)b.cells.size() ? b.cells[c] : std::wstring();
            return _wcsicmp(sa.c_str(), sb.c_str()) < 0;
        };
        if (desc)
            std::stable_sort(m->rows.begin(), m->rows.end(),
                             [&](const ListRow& a, const ListRow& b) { return less(b, a); });
        else
            std::stable_sort(m->rows.begin(), m->rows.end(), less);
    }
    // Строк стало меньше, чем помещается в таблицу, а она была прокручена вниз: Windows убирает полосу
    // прокрутки, но оставляет прокрутку за концом списка — строки есть, но их не видно, и вернуться нечем.
    // Поэтому, пока старые строки ещё на месте и прокрутка работает, возвращаем таблицу в начало.
    int count = (int)m->rows.size(), oldCount = ListView_GetItemCount(list);
    int per = std::max(1, ListView_GetCountPerPage(list));
    if (count < oldCount && count <= per && ListView_GetTopIndex(list) > 0) ListView_EnsureVisible(list, 0, FALSE);
    ListView_SetItemCountEx(list, count, LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
    if (count > 0 && count <= per && ListView_GetTopIndex(list) > 0) ListView_Scroll(list, 0, -1000000);  // запасной путь
    int sel = -1;
    if (!m->selectedKey.empty())
        for (size_t i = 0; i < m->rows.size(); ++i)
            if (m->rows[i].key == m->selectedKey) {
                sel = (int)i;
                break;
            }
    ListView_SetItemState(list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    if (sel >= 0) ListView_SetItemState(list, sel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    InvalidateRect(list, nullptr, FALSE);
    InvalidateRect(ListView_GetHeader(list), nullptr, FALSE);
    m->applying = false;
}

bool HandleListNotify(NMHDR* nm, LRESULT& result, bool& selectionChanged) {
    selectionChanged = false;
    ListModel* m = GetModel(nm->hwndFrom);
    if (!m) return false;
    switch (nm->code) {
        case LVN_GETDISPINFOW: {
            NMLVDISPINFOW* di = (NMLVDISPINFOW*)nm;
            if (di->item.mask & LVIF_TEXT) {
                di->item.pszText[0] = 0;
                int i = di->item.iItem, s = di->item.iSubItem;
                if (i >= 0 && i < (int)m->rows.size() && s < (int)m->rows[i].cells.size())
                    lstrcpynW(di->item.pszText, m->rows[i].cells[s].c_str(), di->item.cchTextMax);
            }
            result = 0;
            return true;
        }
        case NM_CUSTOMDRAW: {
            NMLVCUSTOMDRAW* cd = (NMLVCUSTOMDRAW*)nm;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) {
                result = CDRF_NOTIFYITEMDRAW;
                return true;
            }
            int i = (int)cd->nmcd.dwItemSpec;
            if (i < 0 || i >= (int)m->rows.size()) {
                result = CDRF_DODEFAULT;
                return true;
            }
            const ListRow& row = m->rows[i];
            bool sel = ListView_GetItemState(nm->hwndFrom, i, LVIS_SELECTED) != 0;
            COLORREF bk = sel ? RGB(44, 66, 112) : ((i % 2) ? col::panel2 : col::panel);
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                cd->nmcd.uItemState &= ~(CDIS_SELECTED | CDIS_FOCUS);
                cd->clrTextBk = bk;
                cd->clrText = row.color != col::none ? row.color : col::text;
                result = CDRF_NOTIFYSUBITEMDRAW;
                return true;
            }
            if (cd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
                cd->nmcd.uItemState &= ~(CDIS_SELECTED | CDIS_FOCUS);
                int s = cd->iSubItem;
                COLORREF c = (s >= 0 && s < 16) ? row.cellColor[s] : col::none;
                if (c == col::none) c = row.color != col::none ? row.color : col::text;
                cd->clrText = c;
                cd->clrTextBk = bk;
                result = CDRF_NEWFONT;
                return true;
            }
            result = CDRF_DODEFAULT;
            return true;
        }
        case LVN_COLUMNCLICK: {
            NMLISTVIEW* lv = (NMLISTVIEW*)nm;
            if (m->sortCol == lv->iSubItem) m->sortDesc = !m->sortDesc;
            else {
                m->sortCol = lv->iSubItem;
                m->sortDesc = true;
            }
            ListApply(nm->hwndFrom);
            result = 0;
            return true;
        }
        case LVN_ITEMCHANGED: {
            NMLISTVIEW* lv = (NMLISTVIEW*)nm;
            if (!m->applying && lv->iItem >= 0 && lv->iItem < (int)m->rows.size() && (lv->uChanged & LVIF_STATE) &&
                (lv->uNewState & LVIS_SELECTED) && !(lv->uOldState & LVIS_SELECTED)) {
                m->selectedKey = m->rows[lv->iItem].key;
                selectionChanged = true;
            }
            result = 0;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- ini
void IniPut(const wchar_t* sec, const wchar_t* key, const std::wstring& v) {
    WritePrivateProfileStringW(sec, key, v.c_str(), g_iniPath.c_str());
}

std::wstring IniGet(const wchar_t* sec, const wchar_t* key, const std::wstring& def) {
    wchar_t buf[2048];
    GetPrivateProfileStringW(sec, key, def.c_str(), buf, 2048, g_iniPath.c_str());
    return buf;
}

void IniSaveEdit(const wchar_t* sec, const wchar_t* key, HWND h) { IniPut(sec, key, GetText(h)); }

void IniLoadEdit(const wchar_t* sec, const wchar_t* key, HWND h) {
    std::wstring v = IniGet(sec, key, L"\x01");
    if (v != L"\x01") SetWindowTextW(h, v.c_str());
}

void IniSaveToggle(const wchar_t* sec, const wchar_t* key, HWND h) { IniPut(sec, key, IsOn(h) ? L"1" : L"0"); }

void IniLoadToggle(const wchar_t* sec, const wchar_t* key, HWND h) {
    std::wstring v = IniGet(sec, key, L"");
    if (v == L"1") SetOn(h, true);
    else if (v == L"0") SetOn(h, false);
}
