// Оформление и общие элементы интерфейса (тёмная тема, кнопки, таблицы).
#pragma once
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <commctrl.h>

#include <cmath>
#include <string>
#include <vector>

// ---------------------------------------------------------------- цвета
namespace col {
constexpr COLORREF bg = RGB(19, 23, 34);         // фон страницы
constexpr COLORREF sidebar = RGB(13, 16, 25);    // левое меню
constexpr COLORREF panel = RGB(30, 33, 48);      // таблицы, графики
constexpr COLORREF panel2 = RGB(36, 40, 57);     // чередование строк
constexpr COLORREF input = RGB(42, 46, 63);      // поля ввода
constexpr COLORREF border = RGB(58, 63, 84);
constexpr COLORREF text = RGB(222, 225, 235);
constexpr COLORREF muted = RGB(139, 144, 163);
constexpr COLORREF accent = RGB(59, 130, 246);
constexpr COLORREF green = RGB(34, 197, 94);
constexpr COLORREF greenBg = RGB(27, 67, 50);
constexpr COLORREF red = RGB(239, 68, 68);
constexpr COLORREF redBg = RGB(92, 26, 26);
constexpr COLORREF yellow = RGB(234, 179, 8);
constexpr COLORREF none = CLR_INVALID;
}  // namespace col

// ---------------------------------------------------------------- общее
extern int g_dpi;
inline int S(int v) { return MulDiv(v, g_dpi, 96); }

extern HFONT g_font, g_fontBold, g_fontTitle, g_fontSmall, g_fontBig, g_fontMono;
extern std::wstring g_iniPath;
extern std::wstring g_exeDir;

void UiInit();  // шрифты, классы окон
HBRUSH Brush(COLORREF c);

std::wstring W(const std::string& utf8);
std::string U8(const std::wstring& w);
std::wstring Fmt(const wchar_t* fmt, ...);
std::wstring FmtPrice(double p);
std::wstring FmtVol(double usd);
std::wstring FmtDuration(double sec);
std::wstring FmtTime(double unixSec, bool withDate = false);

std::wstring GetText(HWND h);
double GetNum(HWND h, double def);  // понимает и "0,5", и "0.5"
void SetText(HWND h, const std::wstring& s);

// ---------------------------------------------------------------- элементы
enum BtnKind { BTN_PRIMARY = 1, BTN_NORMAL, BTN_DANGER, BTN_TOGGLE, BTN_NAV };

HWND MakeLabel(HWND parent, const wchar_t* text, COLORREF fg = col::text, HFONT font = nullptr, int id = 0,
               bool wrap = false);
HWND MakeEdit(HWND parent, int id, const wchar_t* text);
HWND MakeButton(HWND parent, int id, const wchar_t* text, BtnKind kind);
HWND MakeToggle(HWND parent, int id, const wchar_t* text, bool on);
HWND MakeCombo(HWND parent, int id);
HWND MakeMemo(HWND parent, int id);  // многострочный текст только для чтения

void SetButtonKind(HWND h, BtnKind kind);
int ButtonKind(HWND h);  // 0 — не наша кнопка
void SetNavState(HWND navButton, bool selected, bool dot);
void SetCtlBg(HWND h, COLORREF bg);  // фон под элементом, если он лежит не на обычном фоне
bool IsOn(HWND toggle);
void SetOn(HWND toggle, bool on);
void SetLabelColor(HWND h, COLORREF c);

// Возвращает true, если сообщение обработано (общие для всех окон вещи)
bool DrawOwnerButton(const DRAWITEMSTRUCT* dis);
bool HandleCtlColor(UINT msg, WPARAM wp, LPARAM lp, LRESULT& result);
void PaintEditFrames(HWND page, HDC dc);  // рамки вокруг полей ввода
int TextWidth(HWND h);                    // ширина текста элемента

// Раскладка элементов в строку с переносом
struct Flow {
    int x0, x, y, maxX, rowH, gap;
    Flow(int left, int top, int right, int rowHeight = 0, int gapPx = 0);
    void Add(HWND h, int w = -1, int extraGap = 0);  // w=-1 — по ширине текста
    // Если группа элементов (по ширине текста) не помещается в остаток строки — перенести её целиком.
    void KeepTogether(const std::vector<HWND>& group);
    void Space(int px) { x += px; }
    void NewLine();
    int Bottom() const { return y + rowH; }
};

// ---------------------------------------------------------------- таблица
struct ListRow {
    std::string key;                 // уникальный ключ строки (для выделения)
    std::vector<std::wstring> cells;
    std::vector<double> sort;        // числа для сортировки (NAN = сортировать как текст)
    COLORREF color = col::none;      // цвет текста строки
    COLORREF cellColor[16];          // цвет отдельных ячеек
    ListRow() {
        for (auto& c : cellColor) c = col::none;
    }
};
struct ListModel {
    std::vector<ListRow> rows;
    int sortCol = -1;
    bool sortDesc = true;
    std::string selectedKey;
    bool applying = false;
    std::vector<int> colW;  // базовые ширины колонок (растягиваются под ширину таблицы)
};
struct ListColumn {
    const wchar_t* title;
    int width;
    bool right;
};
HWND MakeList(HWND parent, int id, const std::vector<ListColumn>& cols, ListModel* model);
void ListApply(HWND list);  // после изменения model->rows: сортировка, количество строк, выделение
// Обработка общих уведомлений таблицы. selectionChanged = пользователь выбрал строку.
bool HandleListNotify(NMHDR* nm, LRESULT& result, bool& selectionChanged);
ListModel* GetModel(HWND list);

// ---------------------------------------------------------------- настройки (ini)
void IniPut(const wchar_t* sec, const wchar_t* key, const std::wstring& v);
std::wstring IniGet(const wchar_t* sec, const wchar_t* key, const std::wstring& def);
void IniSaveEdit(const wchar_t* sec, const wchar_t* key, HWND h);
void IniLoadEdit(const wchar_t* sec, const wchar_t* key, HWND h);
void IniSaveToggle(const wchar_t* sec, const wchar_t* key, HWND h);
void IniLoadToggle(const wchar_t* sec, const wchar_t* key, HWND h);
