#include "history.h"

#include <cstdio>
#include <cstdlib>

std::wstring HistoryFile(const wchar_t* name) {
    std::wstring dir = g_exeDir + L"\\history";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\" + name;
}

bool ReadCsvRows(const std::wstring& path, std::vector<std::vector<std::string>>& rows) {
    rows.clear();
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::string data;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
    fclose(f);
    size_t pos = 0;
    bool header = true;
    while (pos < data.size()) {
        size_t e = data.find('\n', pos);
        if (e == std::string::npos) e = data.size();
        std::string line = data.substr(pos, e - pos);
        pos = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (header) {
            header = false;
            continue;
        }
        std::vector<std::string> cells;
        size_t s = 0;
        for (;;) {
            size_t c = line.find(',', s);
            cells.push_back(line.substr(s, c == std::string::npos ? std::string::npos : c - s));
            if (c == std::string::npos) break;
            s = c + 1;
        }
        rows.push_back(std::move(cells));
    }
    return true;
}

bool WriteCsvRows(const std::wstring& path, const std::string& header, const std::vector<std::string>& lines) {
    std::wstring tmp = path + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    fputs(header.c_str(), f);
    fputc('\n', f);
    for (auto& l : lines) {
        fputs(l.c_str(), f);
        fputc('\n', f);
    }
    bool ok = fclose(f) == 0;
    // сначала пишем во временный файл: если программа упадёт посередине, старая история не пропадёт
    return ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::string RowKey(const std::string& itemKey, double start) {
    return itemKey + "@" + std::to_string((long long)start);
}

std::string ItemOfRow(const std::string& rowKey) {
    size_t p = rowKey.rfind('@');
    return p == std::string::npos ? rowKey : rowKey.substr(0, p);
}

void SetSegment(HWND nowBtn, HWND histBtn, bool hist) {
    SetButtonKind(nowBtn, hist ? BTN_NORMAL : BTN_PRIMARY);
    SetButtonKind(histBtn, hist ? BTN_PRIMARY : BTN_NORMAL);
}

bool AskClearHistory(HWND parent, const wchar_t* what) {
    std::wstring q = std::wstring(L"Удалить всю историю раздела «") + what + L"»? Это нельзя отменить.";
    return MessageBoxW(GetAncestor(parent, GA_ROOT), q.c_str(), L"Очистить историю",
                       MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}

std::wstring AgoText(bool active, double end, double now) {
    if (active) return L"сейчас";
    return FmtDuration(now - end) + L" назад";
}
