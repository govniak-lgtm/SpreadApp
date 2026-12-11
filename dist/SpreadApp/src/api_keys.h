// Ключи API бирж. Хранятся в файле рядом с программой, зашифрованные Windows DPAPI
// (расшифровать может только тот же пользователь Windows на том же компьютере).
#pragma once
#include <string>

struct ApiCreds {
    std::string key, secret, pass;  // pass — только для OKX
    bool Set() const { return !key.empty() && !secret.empty(); }
};

ApiCreds ApiLoadCreds(int ex);
bool ApiSaveCreds(int ex, const ApiCreds& c, std::string& err);
void ApiClearCreds(int ex);
