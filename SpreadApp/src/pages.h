// Страницы приложения. Каждая страница — отдельный раздел в левом меню.
#pragma once
#include "ui.h"

enum {
    WM_APP_ARB = WM_APP + 1,      // сканер арбитража прислал новые данные
    WM_APP_FUNDING = WM_APP + 2,  // фандинг обновился
    WM_APP_RUFF = WM_APP + 3,     // прогресс поиска ершей
    WM_APP_RUFF_DONE = WM_APP + 4,
    WM_APP_CANDLES = WM_APP + 5,  // загрузились свечи для графика связки
    WM_APP_ARBSIM = WM_APP + 6,   // симуляция арбитража обновилась
    WM_APP_API = WM_APP + 7,      // торговля по API обновилась
    WM_APP_API_KEYS = WM_APP + 8, // проверка ключей API закончилась
};

struct Page {
    HWND hwnd = nullptr;
    bool ready = false;  // элементы созданы, можно раскладывать
    virtual ~Page() {}
    virtual const wchar_t* Name() = 0;  // текст в меню
    virtual void Create() = 0;          // создать элементы (hwnd уже есть)
    virtual void Layout(int w, int h) = 0;
    virtual void OnCommand(int id, int code, HWND ctl) {}
    virtual LRESULT OnNotify(NMHDR* nm, bool& handled) {
        handled = false;
        return 0;
    }
    virtual void OnSelect(int listId) {}  // пользователь выбрал строку в таблице
    virtual void OnApp(UINT msg, WPARAM wp, LPARAM lp) {}
    virtual void OnTimer(UINT_PTR id) {}
    virtual bool IsRunning() { return false; }
    virtual void Save() {}
    virtual void Load() {}
    virtual void Stop() {}
};

Page* CreateArbPage();
Page* CreateArbSimPage();
Page* CreateApiPage();
Page* CreateFundingPage();
Page* CreateRuffPage();
Page* CreateHelpPage();

void RefreshNav();          // перерисовать индикаторы «работает» в меню
void ShowPage(Page* page);  // переключиться на страницу
