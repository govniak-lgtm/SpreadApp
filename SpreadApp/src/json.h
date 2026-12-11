// Небольшой JSON-парсер (без внешних библиотек).
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace json {

enum class Type { Null, Bool, Number, String, Array, Object };

struct Value {
    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string text;
    std::vector<Value> items;                              // для массива
    std::vector<std::pair<std::string, Value>> fields;     // для объекта

    static const Value& Null() {
        static const Value v;
        return v;
    }

    bool isNull() const { return type == Type::Null; }
    bool isArray() const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }

    const Value& operator[](const char* key) const {
        if (type == Type::Object)
            for (const auto& f : fields)
                if (f.first == key) return f.second;
        return Null();
    }
    const Value& at(size_t i) const {
        if (type == Type::Array && i < items.size()) return items[i];
        return Null();
    }
    bool has(const char* key) const { return !(*this)[key].isNull(); }

    // Число (биржи часто присылают числа строками: "0.123")
    double num(double def = 0) const {
        if (type == Type::Number) return number;
        if (type == Type::String && !text.empty()) {
            char* end = nullptr;
            double v = strtod(text.c_str(), &end);
            if (end != text.c_str()) return v;
        }
        if (type == Type::Bool) return boolean ? 1.0 : 0.0;
        return def;
    }
    long long i64(long long def = 0) const {
        if (type == Type::Number) return (long long)number;
        if (type == Type::String && !text.empty()) {
            char* end = nullptr;
            long long v = strtoll(text.c_str(), &end, 10);
            if (end != text.c_str()) return v;
        }
        return def;
    }
    std::string str() const {
        if (type == Type::String) return text;
        if (type == Type::Number) {
            char b[64];
            snprintf(b, sizeof b, "%.15g", number);
            return b;
        }
        if (type == Type::Bool) return boolean ? "true" : "false";
        return {};
    }
};

class Parser {
public:
    Parser(const char* p, const char* e) : p_(p), e_(e) {}
    bool parse(Value& out) {
        ws();
        if (!value(out, 0)) return false;
        ws();
        return true;
    }

private:
    const char* p_;
    const char* e_;

    void ws() {
        while (p_ < e_ && (*p_ == ' ' || *p_ == '\n' || *p_ == '\r' || *p_ == '\t')) ++p_;
    }
    bool lit(const char* s, size_t n) {
        if ((size_t)(e_ - p_) >= n && strncmp(p_, s, n) == 0) {
            p_ += n;
            return true;
        }
        return false;
    }
    bool value(Value& v, int depth) {
        if (depth > 200) return false;
        ws();
        if (p_ >= e_) return false;
        char c = *p_;
        if (c == '{') return object(v, depth);
        if (c == '[') return array(v, depth);
        if (c == '"') {
            v.type = Type::String;
            return string(v.text);
        }
        if (c == 't') { v.type = Type::Bool; v.boolean = true; return lit("true", 4); }
        if (c == 'f') { v.type = Type::Bool; v.boolean = false; return lit("false", 5); }
        if (c == 'n') { v.type = Type::Null; return lit("null", 4); }
        return number(v);
    }
    bool number(Value& v) {
        const char* s = p_;
        while (p_ < e_ && ((*p_ >= '0' && *p_ <= '9') || *p_ == '.' || *p_ == 'e' || *p_ == 'E' ||
                           *p_ == '-' || *p_ == '+'))
            ++p_;
        if (p_ == s) return false;
        std::string tmp(s, p_);
        v.type = Type::Number;
        v.number = strtod(tmp.c_str(), nullptr);
        return true;
    }
    static void utf8(std::string& o, unsigned cp) {
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F));
        } else {
            o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 0x3F));
            o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F));
        }
    }
    unsigned hex4() {
        unsigned v = 0;
        for (int i = 0; i < 4 && p_ < e_; ++i, ++p_) {
            char c = *p_;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        }
        return v;
    }
    bool string(std::string& o) {
        ++p_;  // открывающая кавычка
        while (p_ < e_) {
            char c = *p_++;
            if (c == '"') return true;
            if (c != '\\') { o += c; continue; }
            if (p_ >= e_) return false;
            char x = *p_++;
            switch (x) {
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'n': o += '\n'; break;
                case 'r': o += '\r'; break;
                case 't': o += '\t'; break;
                case 'u': {
                    if (e_ - p_ < 4) return false;
                    unsigned cp = hex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF && e_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                        p_ += 2;
                        unsigned lo = hex4();
                        if (lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    utf8(o, cp);
                    break;
                }
                default: o += x; break;  // \" \\ \/
            }
        }
        return false;
    }
    bool array(Value& v, int depth) {
        v.type = Type::Array;
        ++p_;
        ws();
        if (p_ < e_ && *p_ == ']') { ++p_; return true; }
        for (;;) {
            v.items.emplace_back();
            if (!value(v.items.back(), depth + 1)) return false;
            ws();
            if (p_ >= e_) return false;
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == ']') { ++p_; return true; }
            return false;
        }
    }
    bool object(Value& v, int depth) {
        v.type = Type::Object;
        ++p_;
        ws();
        if (p_ < e_ && *p_ == '}') { ++p_; return true; }
        for (;;) {
            ws();
            if (p_ >= e_ || *p_ != '"') return false;
            std::string key;
            if (!string(key)) return false;
            ws();
            if (p_ >= e_ || *p_ != ':') return false;
            ++p_;
            v.fields.emplace_back(std::move(key), Value());
            if (!value(v.fields.back().second, depth + 1)) return false;
            ws();
            if (p_ >= e_) return false;
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == '}') { ++p_; return true; }
            return false;
        }
    }
};

inline bool Parse(const std::string& s, Value& out) {
    out = Value();  // разбор дописывает элементы — при повторном использовании переменной старые не должны остаться
    Parser p(s.data(), s.data() + s.size());
    return p.parse(out);
}

}  // namespace json
