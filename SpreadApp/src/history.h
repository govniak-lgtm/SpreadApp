// Общее для «Истории» во вкладках: файлы в папке history, переключатель «Сейчас / История»,
// фоновая загрузка данных для графика.
#pragma once
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ui.h"

// Путь к файлу истории в папке history рядом с программой (папка создаётся при необходимости).
std::wstring HistoryFile(const wchar_t* name);

// Простой CSV без кавычек (в наших полях нет запятых). Первая строка — заголовок, при чтении пропускается.
bool ReadCsvRows(const std::wstring& path, std::vector<std::vector<std::string>>& rows);
bool WriteCsvRows(const std::wstring& path, const std::string& header, const std::vector<std::string>& lines);

// Ключ строки в таблице истории: "<ключ монеты/связки>@<время начала>", чтобы разные эпизоды не путались.
std::string RowKey(const std::string& itemKey, double start);
std::string ItemOfRow(const std::string& rowKey);  // обратно: ключ монеты/связки

// Переключатель «Сейчас / История»: активная кнопка — синяя.
void SetSegment(HWND nowBtn, HWND histBtn, bool hist);
bool AskClearHistory(HWND parent, const wchar_t* what);

// Статус записи истории: «сейчас» или «N назад».
std::wstring AgoText(bool active, double end, double now);

// Фоновая загрузка: fn выполняется в отдельном потоке и заполняет T. Когда готово, окну target приходит msg
// с wParam = номер запроса. Ответы на устаревшие запросы отбрасываются.
template <class T>
class BgLoader {
public:
    void Start(HWND target, UINT msg, std::function<void(T&)> fn) {
        int req = ++req_;
        busy = true;
        std::thread([this, req, target, msg, fn] {
            T r;
            fn(r);
            {
                std::lock_guard<std::mutex> lk(mx_);
                if (req != req_) return;  // уже запросили другое
                ready_ = std::move(r);
            }
            PostMessageW(target, msg, (WPARAM)req, 0);
        }).detach();
    }
    // В обработчике msg: true, если пришёл ответ на последний запрос (результат перемещается в out).
    bool Take(WPARAM wp, T& out) {
        std::lock_guard<std::mutex> lk(mx_);
        if ((int)wp != req_) return false;
        out = std::move(ready_);
        busy = false;
        return true;
    }
    bool busy = false;

private:
    std::mutex mx_;
    std::atomic<int> req_{0};
    T ready_;
};
