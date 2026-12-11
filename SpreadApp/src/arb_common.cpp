#include "arb_common.h"

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

std::string MakeKey(int kind, Leg b, Leg s, const std::string& base) {
    char buf[64];
    snprintf(buf, sizeof buf, "%d|%d%c|%d%c|", kind, b.ex, b.spot ? 's' : 'f', s.ex, s.spot ? 's' : 'f');
    return buf + base;
}

bool ParseLeg(const std::string& s, Leg& l) {
    if (s.size() != 2 || s[0] < '0' || s[0] >= '0' + EX_COUNT || (s[1] != 's' && s[1] != 'f')) return false;
    l.ex = s[0] - '0';
    l.spot = s[1] == 's';
    return true;
}

std::string LegCode(Leg l) { return std::string(1, (char)('0' + l.ex)) + (l.spot ? "s" : "f"); }

bool ParseKey(const std::string& key, int& kind, Leg& b, Leg& s, std::string& base) {
    size_t p1 = key.find('|'), p2 = key.find('|', p1 + 1), p3 = key.find('|', p2 + 1);
    if (p1 == std::string::npos || p2 == std::string::npos || p3 == std::string::npos) return false;
    kind = atoi(key.substr(0, p1).c_str());
    base = key.substr(p3 + 1);
    return kind >= 0 && kind < K_COUNT && !base.empty() && ParseLeg(key.substr(p1 + 1, p2 - p1 - 1), b) &&
           ParseLeg(key.substr(p2 + 1, p3 - p2 - 1), s);
}

std::wstring LegName(Leg l) { return std::wstring(ExName(l.ex)) + (l.spot ? L" спот" : L" фьюч"); }
std::wstring BuyAction(Leg l) { return (l.spot ? L"Купить " : L"Лонг ") + LegName(l); }
std::wstring SellAction(Leg l) { return (l.spot ? L"Продать " : L"Шорт ") + LegName(l); }

std::wstring KindName(int kind, Leg b) {
    switch (kind) {
        case K_SAME_SF: return std::wstring(L"Спот→Фьюч (") + ExName(b.ex) + L")";
        case K_CROSS_SF: return L"Спот→Фьюч, 2 биржи";
        case K_FF: return L"Фьюч↔Фьюч";
        default: return L"Спот↔Спот";
    }
}

const Quote* Snapshot::Find(Leg l, const std::string& base) const {
    const Market& m = l.spot ? spot[l.ex] : fut[l.ex];
    auto it = m.find(base);
    return it == m.end() ? nullptr : &it->second;
}

std::wstring Snapshot::Errors() const {
    std::wstring errs;
    for (int e = 0; e < EX_COUNT; ++e) {
        if (!errS[e].empty()) errs += std::wstring(ExName(e)) + L" спот: " + W(errS[e]) + L".  ";
        if (!errF[e].empty()) errs += std::wstring(ExName(e)) + L" фьюч: " + W(errF[e]) + L".  ";
    }
    return errs;
}

void FetchSnapshot(const bool ex[EX_COUNT], bool needSpot, bool needFut, Snapshot& out) {
    std::vector<std::thread> ts;
    for (int e = 0; e < EX_COUNT; ++e) {
        if (!ex[e]) continue;
        if (needSpot) ts.emplace_back([&out, e] { FetchSpot(e, out.spot[e], out.errS[e]); });
        if (needFut) ts.emplace_back([&out, e] { FetchFutures(e, out.fut[e], out.errF[e]); });
    }
    for (auto& t : ts) t.join();
}

void ForEachPair(const Snapshot& s, const bool ex[EX_COUNT], const bool kind[K_COUNT],
                 const std::function<void(int, Leg, Leg, const std::string&)>& fn) {
    for (int a = 0; a < EX_COUNT; ++a) {
        if (!ex[a]) continue;
        if (kind[K_SAME_SF])
            for (auto& kv : s.spot[a])
                if (s.fut[a].count(kv.first)) fn(K_SAME_SF, {a, true}, {a, false}, kv.first);
        for (int b = 0; b < EX_COUNT; ++b) {
            if (b == a || !ex[b]) continue;
            if (kind[K_CROSS_SF])
                for (auto& kv : s.spot[a])
                    if (s.fut[b].count(kv.first)) fn(K_CROSS_SF, {a, true}, {b, false}, kv.first);
            if (kind[K_FF])  // обе стороны: лонг на a, шорт на b
                for (auto& kv : s.fut[a])
                    if (s.fut[b].count(kv.first)) fn(K_FF, {a, false}, {b, false}, kv.first);
            if (kind[K_SS])
                for (auto& kv : s.spot[a])
                    if (s.spot[b].count(kv.first)) fn(K_SS, {a, true}, {b, true}, kv.first);
        }
    }
}
