// Общее для «Арбитража спредов» и «Симуляции арбитража»: виды связок, ключи, загрузка цен всех бирж.
#pragma once
#include <functional>
#include <string>

#include "net.h"
#include "ui.h"

enum Kind { K_SAME_SF = 0, K_CROSS_SF, K_FF, K_SS, K_COUNT };

// Одна сторона связки: биржа и рынок (спот или фьючерс)
struct Leg {
    int ex = 0;
    bool spot = true;
};

// Ключ связки: "вид|биржа+рынок|биржа+рынок|МОНЕТА", например "2|2f|1f|BP"
std::string MakeKey(int kind, Leg b, Leg s, const std::string& base);
bool ParseLeg(const std::string& s, Leg& l);  // "1f" → Gate фьючерс
bool ParseKey(const std::string& key, int& kind, Leg& b, Leg& s, std::string& base);
std::string LegCode(Leg l);                   // обратно: "1f"

std::wstring LegName(Leg l);     // "Gate фьюч"
std::wstring BuyAction(Leg l);   // "Лонг Gate фьюч" / "Купить Gate спот"
std::wstring SellAction(Leg l);  // "Шорт Gate фьюч" / "Продать Gate спот"
std::wstring KindName(int kind, Leg b);

// Цены спота и фьючерсов всех включённых бирж за один проход
struct Snapshot {
    Market spot[EX_COUNT], fut[EX_COUNT];
    std::string errS[EX_COUNT], errF[EX_COUNT];
    const Quote* Find(Leg l, const std::string& base) const;
    std::wstring Errors() const;  // пусто, если все биржи ответили
};
void FetchSnapshot(const bool ex[EX_COUNT], bool needSpot, bool needFut, Snapshot& out);

// Перебирает все связки включённых видов: покупка на buy, продажа/шорт на sell
void ForEachPair(const Snapshot& s, const bool ex[EX_COUNT], const bool kind[K_COUNT],
                 const std::function<void(int kind, Leg buy, Leg sell, const std::string& base)>& fn);
