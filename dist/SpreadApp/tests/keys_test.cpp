// Проверка шифрованного хранилища ключей: сохранить, прочитать, убедиться,
// что в файле нет открытого текста, удалить.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/api_keys.h"
#include "../src/net.h"

std::wstring g_exeDir;

static bool Contains(const std::string& hay, const char* needle) {
    return hay.find(needle) != std::string::npos;
}

int main(int argc, char** argv) {
    g_exeDir = L".";
    if (argc > 1) {
        g_exeDir.clear();
        for (const char* p = argv[1]; *p; ++p) g_exeDir += (wchar_t)*p;
    }
    int bad = 0;
    std::string err;

    ApiCreds a;
    a.key = "KEY123456";
    a.secret = "SECRET987654";
    a.pass = "PASSPHRASE";
    if (!ApiSaveCreds(EX_BINGX, a, err)) {
        printf("FAIL save: %s\n", err.c_str());
        return 1;
    }
    ApiCreds b = ApiLoadCreds(EX_BINGX);
    if (b.key != a.key || b.secret != a.secret || b.pass != a.pass) {
        printf("FAIL load mismatch: '%s' '%s'\n", b.key.c_str(), b.secret.c_str());
        ++bad;
    }

    ApiCreds o;
    o.key = "OKXKEY";
    o.secret = "OKXSECRET";
    o.pass = "OKXPASS";
    ApiSaveCreds(EX_OKX, o, err);
    ApiCreds c = ApiLoadCreds(EX_OKX);
    if (c.key != o.key || c.secret != o.secret || c.pass != o.pass) {
        printf("FAIL second exchange\n");
        ++bad;
    }

    FILE* f = fopen("api_keys.dat", "rb");
    std::string raw;
    if (f) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) raw.append(buf, n);
        fclose(f);
    }
    if (raw.empty()) {
        printf("FAIL file empty/missing\n");
        ++bad;
    }
    for (const char* secret : {"KEY123456", "SECRET987654", "PASSPHRASE", "OKXKEY"}) {
        if (Contains(raw, secret)) {
            printf("FAIL plaintext found: %s\n", secret);
            ++bad;
        }
    }

    ApiClearCreds(EX_BINGX);
    ApiCreds d = ApiLoadCreds(EX_BINGX);
    if (d.Set()) {
        printf("FAIL clear did not remove\n");
        ++bad;
    }
    ApiCreds e = ApiLoadCreds(EX_OKX);
    if (e.key != o.key) {
        printf("FAIL clear removed the wrong exchange\n");
        ++bad;
    }

    if (bad == 0) printf("OK: storage works, no plaintext\n");
    else printf("FAILED: %d\n", bad);
    return bad ? 1 : 0;
}
