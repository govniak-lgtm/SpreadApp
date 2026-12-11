// Spread Scanner — главное окно: левое меню + страницы.
#include "pages.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <vector>

static HWND g_main = nullptr;
static std::vector<Page*> g_pages;
static std::vector<HWND> g_nav;
static int g_cur = 0;
static HWND g_appTitle, g_appSub, g_footer;

// Режим проверки: SpreadApp.exe --shot файл.bmp --page N --delay сек [--click id[@сек]] [--select listId[@сек]]
static std::wstring g_shotPath;
static int g_shotPage = -1, g_shotDelay = 8, g_shotSelect = 0, g_shotSelectAt = -1, g_shotSelectRow = 0;
// --click id[@сек] нажимает кнопку, --text id=текст[@сек] вписывает текст в поле; оба можно повторять
struct ShotAction {
    int id = 0, ms = 500;
    bool text = false;
    std::wstring value;
};
static std::vector<ShotAction> g_shotClicks;
static DWORD g_shotStart = 0;

enum { ID_NAV0 = 1000, TIMER_NAV = 1, TIMER_SHOT = 2, TIMER_SELECT = 3, TIMER_CLICK = 4 };

// ---------------------------------------------------------------- окно страницы
static LRESULT CALLBACK PageProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    Page* p = (Page*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (m == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        p = (Page*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)p);
        p->hwnd = h;
    }
    if (!p) return DefWindowProcW(h, m, wp, lp);
    LRESULT r;
    switch (m) {
        case WM_ERASEBKGND: {
            RECT rc;
            GetClientRect(h, &rc);
            FillRect((HDC)wp, &rc, Brush(col::bg));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            PaintEditFrames(h, dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_SIZE:
            if (p->ready) p->Layout(LOWORD(lp), HIWORD(lp));
            InvalidateRect(h, nullptr, TRUE);
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORBTN:
            if (HandleCtlColor(m, wp, lp, r)) return r;
            break;
        case WM_DRAWITEM:
            if (DrawOwnerButton((DRAWITEMSTRUCT*)lp)) return TRUE;
            break;
        case WM_COMMAND: {
            HWND ctl = (HWND)lp;
            int id = LOWORD(wp), code = HIWORD(wp);
            if (ctl && ButtonKind(ctl)) {
                if (code == BN_DOUBLECLICKED) code = BN_CLICKED;
                if (code == BN_CLICKED && ButtonKind(ctl) == BTN_TOGGLE) SetOn(ctl, !IsOn(ctl));
            }
            if (ctl && (code == EN_SETFOCUS || code == EN_KILLFOCUS)) {
                RECT rc;
                GetWindowRect(ctl, &rc);
                MapWindowPoints(nullptr, h, (POINT*)&rc, 2);
                InflateRect(&rc, S(8), S(6));
                InvalidateRect(h, &rc, TRUE);
            }
            p->OnCommand(id, code, ctl);
            return 0;
        }
        case WM_NOTIFY: {
            NMHDR* nm = (NMHDR*)lp;
            bool sel = false;
            if (HandleListNotify(nm, r, sel)) {
                if (sel) p->OnSelect((int)nm->idFrom);
                return r;
            }
            bool handled = false;
            r = p->OnNotify(nm, handled);
            if (handled) return r;
            break;
        }
        case WM_TIMER:
            p->OnTimer(wp);
            return 0;
        default:
            if (m >= WM_APP && m < WM_APP + 100) {
                p->OnApp(m, wp, lp);
                return 0;
            }
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ---------------------------------------------------------------- навигация
void RefreshNav() {
    for (size_t i = 0; i < g_nav.size(); ++i) SetNavState(g_nav[i], (int)i == g_cur, g_pages[i]->IsRunning());
}

void ShowPage(Page* page) {
    for (size_t i = 0; i < g_pages.size(); ++i)
        if (g_pages[i] == page) g_cur = (int)i;
    for (size_t i = 0; i < g_pages.size(); ++i)
        ShowWindow(g_pages[i]->hwnd, (int)i == g_cur ? SW_SHOW : SW_HIDE);
    RefreshNav();
}

static void LayoutMain(HWND h) {
    RECT rc;
    GetClientRect(h, &rc);
    int sw = S(232);
    MoveWindow(g_appTitle, S(22), S(20), sw - S(30), S(32), TRUE);
    MoveWindow(g_appSub, S(22), S(52), sw - S(40), S(36), TRUE);  // список бирж — в две строки
    int y = S(96);
    for (HWND n : g_nav) {
        MoveWindow(n, 0, y, sw, S(46), TRUE);
        y += S(48);
    }
    MoveWindow(g_footer, S(22), rc.bottom - S(84), sw - S(40), S(70), TRUE);
    for (Page* p : g_pages) MoveWindow(p->hwnd, sw, 0, std::max(0L, rc.right - sw), rc.bottom, TRUE);
}

static void SaveShot(const std::wstring& path) {
    RECT r;
    GetWindowRect(g_main, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    HDC wdc = GetWindowDC(g_main);
    HDC mdc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, w, h);
    HGDIOBJ old = SelectObject(mdc, bmp);
    PrintWindow(g_main, mdc, 2 /* PW_RENDERFULLCONTENT */);
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = h;
    bi.biPlanes = 1;
    bi.biBitCount = 24;
    bi.biCompression = BI_RGB;
    int stride = (w * 3 + 3) & ~3;
    std::vector<unsigned char> bits((size_t)stride * h);
    SelectObject(mdc, old);
    GetDIBits(mdc, bmp, 0, h, bits.data(), (BITMAPINFO*)&bi, DIB_RGB_COLORS);
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(bi);
    fh.bfSize = fh.bfOffBits + (DWORD)bits.size();
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (f) {
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&bi, sizeof bi, 1, f);
        fwrite(bits.data(), 1, bits.size(), f);
        fclose(f);
    }
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(g_main, wdc);
}

// ---------------------------------------------------------------- главное окно
static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    LRESULT r;
    switch (m) {
        case WM_CREATE: {
            g_main = h;
            g_appTitle = MakeLabel(h, L"Spread Scanner", col::text, g_fontTitle);
            g_appSub = MakeLabel(h, L"BingX · Gate · Bybit · Binance · OKX · AsterDex · Hyperliquid · MEXC", col::muted, g_fontSmall, 0, true);
            g_footer = MakeLabel(h,
                                 L"Цены читаются всегда. Реальные ордера уходят только из раздела «Торговля по API» — "
                                 L"после подтверждения и только в боевом режиме.",
                                 col::muted, g_fontSmall, 0, true);
            for (HWND l : {g_appTitle, g_appSub, g_footer}) SetCtlBg(l, col::sidebar);

            g_pages = {CreateArbPage(), CreateArbSimPage(), CreateApiPage(), CreateFundingPage(), CreateRuffPage(),
                       CreateHelpPage()};
            for (size_t i = 0; i < g_pages.size(); ++i) {
                HWND nb = MakeButton(h, ID_NAV0 + (int)i, g_pages[i]->Name(), BTN_NAV);
                SetCtlBg(nb, col::sidebar);
                g_nav.push_back(nb);
                CreateWindowExW(WS_EX_CONTROLPARENT, L"SkPage", L"", WS_CHILD | WS_CLIPCHILDREN, 0, 0, 10, 10, h,
                                nullptr, GetModuleHandleW(nullptr), g_pages[i]);
                g_pages[i]->Create();
                g_pages[i]->Load();
                g_pages[i]->ready = true;
            }
            int start = _wtoi(IniGet(L"app", L"page", L"0").c_str());
            if (g_shotPage >= 0) start = g_shotPage;
            if (start < 0 || start >= (int)g_pages.size()) start = 0;
            ShowPage(g_pages[start]);
            LayoutMain(h);
            SetTimer(h, TIMER_NAV, 1000, nullptr);
            if (!g_shotPath.empty()) {
                g_shotStart = GetTickCount();
                SetTimer(h, TIMER_SHOT, g_shotDelay * 1000, nullptr);
                if (!g_shotClicks.empty()) SetTimer(h, TIMER_CLICK, 250, nullptr);
                int selAt = g_shotSelectAt >= 0 ? g_shotSelectAt : std::max(1, g_shotDelay - 3);
                if (g_shotSelect) SetTimer(h, TIMER_SELECT, std::max(1, selAt) * 1000, nullptr);
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);
            RECT side = rc;
            side.right = S(232);
            FillRect(dc, &side, Brush(col::sidebar));
            RECT line = side;
            line.left = side.right - 1;
            FillRect(dc, &line, Brush(col::border));
            RECT rest = rc;
            rest.left = side.right;
            FillRect(dc, &rest, Brush(col::bg));
            EndPaint(h, &ps);
            return 0;
        }
        case WM_SIZE:
            LayoutMain(h);
            InvalidateRect(h, nullptr, TRUE);
            return 0;
        case WM_GETMINMAXINFO: {
            MINMAXINFO* mi = (MINMAXINFO*)lp;
            mi->ptMinTrackSize.x = S(1080);
            mi->ptMinTrackSize.y = S(680);
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id >= ID_NAV0 && id < ID_NAV0 + (int)g_pages.size()) ShowPage(g_pages[id - ID_NAV0]);
            return 0;
        }
        case WM_DRAWITEM:
            if (DrawOwnerButton((DRAWITEMSTRUCT*)lp)) return TRUE;
            break;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            if (HandleCtlColor(m, wp, lp, r)) {
                if (m == WM_CTLCOLORBTN) r = (LRESULT)Brush(col::sidebar);
                return r;
            }
            break;
        case WM_TIMER:
            if (wp == TIMER_NAV) RefreshNav();
            else if (wp == TIMER_CLICK) {
                int elapsed = (int)(GetTickCount() - g_shotStart);
                HWND page = g_pages[g_cur]->hwnd;
                for (auto& c : g_shotClicks) {
                    if (c.id == 0 || c.ms > elapsed) continue;
                    HWND ctl = GetDlgItem(page, c.id);
                    if (ctl && c.text) SetWindowTextW(ctl, c.value.c_str());
                    else if (ctl) SendMessageW(page, WM_COMMAND, MAKEWPARAM(c.id, BN_CLICKED), (LPARAM)ctl);
                    c.id = 0;  // выполнено
                }
            } else if (wp == TIMER_SELECT) {
                KillTimer(h, TIMER_SELECT);
                HWND list = GetDlgItem(g_pages[g_cur]->hwnd, g_shotSelect);
                if (list && ListView_GetItemCount(list) > 0) {
                    int row = std::min(g_shotSelectRow, ListView_GetItemCount(list) - 1);
                    SetFocus(list);
                    ListView_SetItemState(list, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                    ListView_EnsureVisible(list, row, FALSE);  // как будто пользователь прокрутил до строки
                }
            } else if (wp == TIMER_SHOT) {
                KillTimer(h, TIMER_SHOT);
                SaveShot(g_shotPath);
                PostMessageW(h, WM_CLOSE, 0, 0);
            }
            return 0;
        case WM_CLOSE:
            for (Page* p : g_pages) {
                if (g_shotPath.empty()) p->Save();
                p->Stop();
            }
            if (g_shotPath.empty()) IniPut(L"app", L"page", Fmt(L"%d", g_cur));
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// Включает современные элементы Windows (Common Controls v6) по манифесту из ресурса 101.
static void EnableVisualStyles(const wchar_t* exePath) {
    ACTCTXW ac{};
    ac.cbSize = sizeof(ac);
    ac.dwFlags = ACTCTX_FLAG_HMODULE_VALID | ACTCTX_FLAG_RESOURCE_NAME_VALID;
    ac.hModule = GetModuleHandleW(nullptr);
    ac.lpSource = exePath;
    ac.lpResourceName = MAKEINTRESOURCEW(101);
    HANDLE h = CreateActCtxW(&ac);
    if (h != INVALID_HANDLE_VALUE) {
        ULONG_PTR cookie = 0;
        ActivateActCtx(h, &cookie);  // остаётся активным всё время работы программы
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    EnableVisualStyles(exe);
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);

    g_exeDir = exe;
    g_exeDir = g_exeDir.substr(0, g_exeDir.find_last_of(L"\\/"));
    g_iniPath = g_exeDir + L"\\SpreadApp.ini";

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i + 1 < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--shot") g_shotPath = argv[++i];
        else if (a == L"--page") g_shotPage = _wtoi(argv[++i]);
        else if (a == L"--delay") g_shotDelay = std::max(1, _wtoi(argv[++i]));
        else if (a == L"--click" || a == L"--select" || a == L"--text") {
            std::wstring v = argv[++i];
            size_t at = v.rfind(L'@');
            int id = _wtoi(v.c_str());
            int sec = at == std::wstring::npos ? -1 : _wtoi(v.c_str() + at + 1);
            if (a == L"--click" || a == L"--text") {
                ShotAction act;
                act.id = id;
                act.ms = sec < 0 ? 500 : sec * 1000;
                if (a == L"--text") {
                    size_t eq = v.find(L'=');
                    act.text = true;
                    act.value = eq == std::wstring::npos ? L"" : v.substr(eq + 1, (at == std::wstring::npos ? v.size() : at) - eq - 1);
                }
                g_shotClicks.push_back(act);
            } else {
                g_shotSelect = id;
                g_shotSelectAt = sec;
                size_t hash = v.find(L'#');  // --select 120@20#50 — выбрать 51-ю строку
                if (hash != std::wstring::npos) g_shotSelectRow = std::max(0, _wtoi(v.c_str() + hash + 1));
            }
        }
    }
    if (argv) LocalFree(argv);

    UiInit();

    WNDCLASSW wc{};
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(2));
    if (!wc.hIcon) wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wc.lpfnWndProc = MainProc;
    wc.lpszClassName = L"SkMain";
    RegisterClassW(&wc);
    wc.hIcon = nullptr;
    wc.lpfnWndProc = PageProc;
    wc.lpszClassName = L"SkPage";
    RegisterClassW(&wc);

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int w = std::min(S(1440), (int)(work.right - work.left) - S(20));
    int hgt = std::min(S(900), (int)(work.bottom - work.top) - S(20));
    int x = work.left + (work.right - work.left - w) / 2, y = work.top + (work.bottom - work.top - hgt) / 2;
    if (!g_shotPath.empty()) x = -20000;  // режим проверки: окно за пределами экрана, чтобы не мешать

    HWND h = CreateWindowExW(0, L"SkMain", L"Spread Scanner — арбитраж BingX / Gate / Bybit / Binance / OKX / AsterDex / Hyperliquid / MEXC",
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, hgt, nullptr, nullptr, inst, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    ShowWindow(h, g_shotPath.empty() ? show : SW_SHOWNOACTIVATE);
    UpdateWindow(h);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(h, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // Фоновые потоки могут ждать ответа биржи — не ждём их.
    ExitProcess(0);
}
