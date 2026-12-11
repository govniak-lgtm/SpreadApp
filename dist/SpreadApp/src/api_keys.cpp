#include "api_keys.h"

#include <windows.h>
#include <wincrypt.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "net.h"
#include "ui.h"

namespace {

const char kMagic[8] = {'S', 'K', 'A', 'P', 'I', '1', 0, 0};
// Дополнительный секрет DPAPI: чужой процесс того же пользователя тоже сможет расшифровать,
// но случайно скопированный файл на другой машине — нет.
const char kEntropy[] = "SpreadApp/api-keys/v1";

std::wstring KeysFile() { return g_exeDir + L"\\api_keys.dat"; }

std::string ReadBinary(const std::wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return {};
    std::string data;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
    fclose(f);
    return data;
}

bool WriteBinary(const std::wstring& path, const std::string& data) {
    std::wstring tmp = path + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    fwrite(data.data(), 1, data.size(), f);
    bool ok = fclose(f) == 0;
    return ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

bool Encrypt(const std::string& plain, std::string& out) {
    DATA_BLOB in{(DWORD)plain.size(), (BYTE*)plain.data()};
    DATA_BLOB ent{(DWORD)strlen(kEntropy), (BYTE*)kEntropy};
    DATA_BLOB res{};
    if (!CryptProtectData(&in, L"SpreadApp API keys", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &res))
        return false;
    out.assign((char*)res.pbData, res.cbData);
    LocalFree(res.pbData);
    return true;
}

bool Decrypt(const std::string& blob, std::string& plain) {
    if (blob.empty()) return false;
    DATA_BLOB in{(DWORD)blob.size(), (BYTE*)blob.data()};
    DATA_BLOB ent{(DWORD)strlen(kEntropy), (BYTE*)kEntropy};
    DATA_BLOB res{};
    if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &res)) return false;
    plain.assign((char*)res.pbData, res.cbData);
    LocalFree(res.pbData);
    return true;
}

// Файл: "SKAPI1\0\0" + 4 байта длины + зашифрованный текст.
std::string ReadPlain() {
    std::string data = ReadBinary(KeysFile());
    if (data.size() < 12 || memcmp(data.data(), kMagic, 8) != 0) return {};
    DWORD len = 0;
    memcpy(&len, data.data() + 8, 4);
    if (len == 0 || len > data.size() - 12) return {};
    std::string plain;
    if (!Decrypt(data.substr(12, len), plain)) return {};
    return plain;
}

bool WritePlain(const std::string& plain, std::string& err) {
    std::string blob;
    if (!Encrypt(plain, blob)) {
        err = "не удалось зашифровать ключи (DPAPI)";
        return false;
    }
    std::string data(kMagic, 8);
    DWORD len = (DWORD)blob.size();
    data.append((const char*)&len, 4);
    data += blob;
    if (!WriteBinary(KeysFile(), data)) {
        err = "не удалось записать api_keys.dat рядом с программой";
        return false;
    }
    return true;
}

// Строки: "<биржа>\t<ключ>\t<секрет>\t<пароль>"
void Parse(const std::string& plain, std::vector<ApiCreds>& out) {
    out.assign(EX_COUNT, ApiCreds());
    size_t pos = 0;
    while (pos < plain.size()) {
        size_t e = plain.find('\n', pos);
        if (e == std::string::npos) e = plain.size();
        std::string line = plain.substr(pos, e - pos);
        pos = e + 1;
        std::vector<std::string> f;
        size_t s = 0;
        for (;;) {
            size_t t = line.find('\t', s);
            f.push_back(line.substr(s, t == std::string::npos ? std::string::npos : t - s));
            if (t == std::string::npos) break;
            s = t + 1;
        }
        if (f.size() < 4) continue;
        int ex = atoi(f[0].c_str());
        if (ex < 0 || ex >= EX_COUNT) continue;
        out[ex].key = f[1];
        out[ex].secret = f[2];
        out[ex].pass = f[3];
    }
}

std::string Serialize(const std::vector<ApiCreds>& all) {
    std::string plain;
    for (int ex = 0; ex < EX_COUNT; ++ex) {
        if (!all[ex].Set()) continue;
        plain += std::to_string(ex) + "\t" + all[ex].key + "\t" + all[ex].secret + "\t" + all[ex].pass + "\n";
    }
    return plain;
}

}  // namespace

ApiCreds ApiLoadCreds(int ex) {
    std::vector<ApiCreds> all;
    Parse(ReadPlain(), all);
    return (ex >= 0 && ex < EX_COUNT) ? all[ex] : ApiCreds();
}

bool ApiSaveCreds(int ex, const ApiCreds& c, std::string& err) {
    if (ex < 0 || ex >= EX_COUNT) {
        err = "неизвестная биржа";
        return false;
    }
    std::vector<ApiCreds> all;
    Parse(ReadPlain(), all);
    all[ex] = c;
    return WritePlain(Serialize(all), err);
}

void ApiClearCreds(int ex) {
    std::vector<ApiCreds> all;
    Parse(ReadPlain(), all);
    if (ex < 0 || ex >= EX_COUNT) return;
    all[ex] = ApiCreds();
    std::string err;
    WritePlain(Serialize(all), err);
}
