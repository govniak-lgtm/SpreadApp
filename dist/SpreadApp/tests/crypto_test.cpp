// Проверка crypto.h на тестовых векторах: программа печатает результаты,
// питон-скрипт рядом сравнивает их с hashlib/hmac.
#include <cstdio>
#include <string>
#include <vector>

#include "../src/crypto.h"

int main() {
    std::vector<std::string> inputs = {
        "", "abc", "The quick brown fox jumps over the lazy dog",
        std::string(55, 'a'), std::string(56, 'a'), std::string(63, 'a'), std::string(64, 'a'),
        std::string(111, 'b'), std::string(112, 'b'), std::string(127, 'b'), std::string(128, 'b'),
        std::string(1000, 'c'), "БТС-ЮСДТ тест подписи"};

    printf("SHA256\n");
    for (auto& s : inputs) printf("%s\n", crypto::Sha256Hex(s).c_str());
    printf("SHA512\n");
    for (auto& s : inputs) printf("%s\n", crypto::Sha512Hex(s).c_str());

    struct KV { std::string key, msg; };
    std::vector<KV> kv = {
        {"key", "The quick brown fox jumps over the lazy dog"},
        {"", ""},
        {std::string(70, 'k'), std::string(200, 'm')},
        {"secret", "timestamp=1700000000000&symbol=BTCUSDT&side=BUY&type=MARKET&quantity=0.001"},
        {"секрет", "проверка"}};
    printf("HMACSHA256\n");
    for (auto& p : kv) printf("%s\n", crypto::HmacSha256Hex(p.key, p.msg).c_str());
    printf("HMACSHA512\n");
    for (auto& p : kv) printf("%s\n", crypto::HmacSha512Hex(p.key, p.msg).c_str());
    printf("HMACB64\n");
    for (auto& p : kv) printf("%s\n", crypto::HmacSha256Base64(p.key, p.msg).c_str());
    printf("B64\n");
    for (auto& s : inputs) printf("%s\n", crypto::Base64(s).c_str());
    return 0;
}
