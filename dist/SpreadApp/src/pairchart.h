// График связки в стиле терминала: сверху свечи цены с объёмами, снизу спред между двумя рынками
// с подписями пиков, заливкой выше/ниже нуля и плашками «купить / продать» справа.
#pragma once
#include <cmath>

#include "net.h"
#include "ui.h"

// Вертикальная отметка на графике (например, вход и выход сделки)
struct ChartMark {
    double t = 0;  // unix, сек
    std::wstring text;
    COLORREF color = RGB(41, 98, 255);
};

// Горизонтальный уровень в нижней панели (например, порог выхода)
struct ChartLevel {
    double v = 0;  // значение, %
    std::wstring text;
    COLORREF color = RGB(234, 179, 8);
};

struct PairChartData {
    std::vector<ChartMark> marks;
    std::vector<ChartLevel> levels;
    bool junctionLabels = true;   // подписывать границу «по свечам | по стакану»
    std::vector<Candle> candles;  // верхняя панель
    bool lower = true;            // показывать нижнюю панель (спред / фандинг)
    std::wstring lowerName = L"Спред";               // заголовок нижней панели
    std::wstring liveLabel = L"сейчас по стакану ";  // подпись текущего значения в легенде
    std::wstring lastLabel = L"по свечам ";          // подпись последнего значения линии (пусто — не показывать)
    int labelDec = 2;             // знаков после запятой в подписях пиков
    std::vector<double> spread;   // столько же значений, сколько свечей (NAN — нет данных)
    std::vector<char> spreadBook; // 1 — значение посчитано по стакану (bid/ask), 0 — по закрытию свечей
    bool bookMode = false;        // режим «спред по стакану»: часть по свечам рисуется бледно
    int tfMin = 1;
    std::wstring coin;            // "MON"
    std::wstring candleLeg;       // чьи свечи сверху: "Gate фьюч"
    std::wstring spreadTitle;     // "Лонг Gate фьюч → Шорт Bybit фьюч"
    std::wstring buyLeg, sellLeg; // "Gate фьюч" (пусто — плашек «купить/продать» нет)
    std::wstring buyWord, sellWord;  // "КУПИТЬ"/"ЛОНГ", "ПРОДАТЬ"/"ШОРТ"
    double buyPrice = 0, sellPrice = 0;  // живые цены из стакана
    double liveSpread = NAN;             // живой спред по стакану, %
    std::wstring note;            // доп. текст в легенде спреда
    std::wstring message;         // показывается, когда свечей нет (загрузка/ошибка/подсказка)
    bool light = false;           // светлая тема графика
    std::string viewKey;          // смена ключа сбрасывает масштаб
};

HWND MakePairChart(HWND parent, int id);
void PairChartSet(HWND chart, const PairChartData& data);
