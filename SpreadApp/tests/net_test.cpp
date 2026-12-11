// Проверка сети и подписанного запроса: публичные часы Binance и приватный запрос
// с заведомо неверным ключом (должен вернуть понятную ошибку, а не пустоту).
#include <cstdio>
#include <string>

#include "../src/net.h"

int main() {
    std::string err;
    std::string t = HttpGet("https://api.binance.com/api/v3/time", err);
    printf("public: %s | err=%s\n", t.empty() ? "(empty)" : t.c_str(), err.c_str());

    err.clear();
    int status = 0;
    std::string body = HttpSigned(L"GET", "https://api.binance.com/api/v3/account?timestamp=1700000000000&signature=bad",
                                  "X-MBX-APIKEY: fake-key\r\n", "", err, &status);
    printf("private: status=%d body=%s err=%s\n", status, body.empty() ? "(empty)" : body.c_str(), err.c_str());
    return 0;
}
