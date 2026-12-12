// Minimal JSON library (parser + serializer), header-only.
// No external dependencies - C++17 standard library only.
#pragma once

#include <string>
#include <vector>
#include <utility>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <stdexcept>
#include <cmath>

namespace mj {

enum class Type { Null, Bool, Number, String, Array, Object };

struct Value;
using Array = std::vector<Value>;

struct Value {
    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;

    Value() = default;

    static Value mkBool(bool v) { Value x; x.type = Type::Bool; x.b = v; return x; }
    static Value mkNum(double v) { Value x; x.type = Type::Number; x.num = v; return x; }
    static Value mkStr(std::string v) { Value x; x.type = Type::String; x.str = std::move(v); return x; }
    static Value mkArr() { Value x; x.type = Type::Array; return x; }
    static Value mkObj() { Value x; x.type = Type::Object; return x; }

    bool is_null() const { return type == Type::Null; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_number() const { return type == Type::Number; }
    bool is_string() const { return type == Type::String; }
    bool is_array() const { return type == Type::Array; }
    bool is_object() const { return type == Type::Object; }

    // Access object field (nullptr if not present)
    const Value* find(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }

    // Object field (created on demand)
    Value& operator[](const std::string& key) {
        if (type != Type::Object) { type = Type::Object; obj.clear(); }
        for (auto& kv : obj) {
            if (kv.first == key) return kv.second;
        }
        obj.emplace_back(key, Value());
        return obj.back().second;
    }

    // Append element (array)
    void push(Value v) {
        if (type != Type::Array) { type = Type::Array; arr.clear(); }
        arr.push_back(std::move(v));
    }

    std::string as_string(const std::string& def = "") const {
        return type == Type::String ? str : def;
    }
    double as_number(double def = 0.0) const {
        return type == Type::Number ? num : def;
    }
    bool as_bool(bool def = false) const {
        return type == Type::Bool ? b : def;
    }
};

// Convenience free wrappers
inline Value mkBool(bool v) { return Value::mkBool(v); }
inline Value mkNum(double v) { return Value::mkNum(v); }
inline Value mkStr(std::string v) { return Value::mkStr(std::move(v)); }
inline Value mkArr() { return Value::mkArr(); }
inline Value mkObj() { return Value::mkObj(); }

// ---------------------------------------------------------------- Serializer

inline void dump_str(const std::string& s, std::string& out) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
        }
    }
    out += '"';
}

inline void dump_into(const Value& v, std::string& out) {
    switch (v.type) {
        case Type::Null:
            out += "null";
            break;
        case Type::Bool:
            out += v.b ? "true" : "false";
            break;
        case Type::Number: {
            char buf[64];
            double d = v.num;
            if (d == std::floor(d) && std::fabs(d) < 1e15) {
                snprintf(buf, sizeof(buf), "%lld", (long long)d);
            } else {
                snprintf(buf, sizeof(buf), "%.10g", d);
            }
            out += buf;
            break;
        }
        case Type::String:
            dump_str(v.str, out);
            break;
        case Type::Array: {
            out += '[';
            for (size_t k = 0; k < v.arr.size(); k++) {
                if (k) out += ',';
                dump_into(v.arr[k], out);
            }
            out += ']';
            break;
        }
        case Type::Object: {
            out += '{';
            for (size_t k = 0; k < v.obj.size(); k++) {
                if (k) out += ',';
                dump_str(v.obj[k].first, out);
                out += ':';
                dump_into(v.obj[k].second, out);
            }
            out += '}';
            break;
        }
    }
}

inline std::string dump(const Value& v) {
    std::string out;
    dump_into(v, out);
    return out;
}

// ---------------------------------------------------------------- Parser

struct ParseError : std::runtime_error {
    explicit ParseError(const std::string& m) : std::runtime_error(m) {}
};

inline void utf8_encode(uint32_t cp, std::string& out) {
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

struct Parser {
    const std::string& s;
    size_t i = 0;

    explicit Parser(const std::string& src) : s(src) {}

    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    }

    Value parse() {
        Value v = parse_value();
        ws();
        if (i != s.size()) throw ParseError("trailing characters after JSON");
        return v;
    }

    Value parse_value() {
        ws();
        if (i >= s.size()) throw ParseError("unexpected end of JSON");
        char c = s[i];
        if (c == '{') return parse_object();
        if (c == '[') return parse_array();
        if (c == '"') return Value::mkStr(parse_string());
        if (c == 't') { expect("true"); return Value::mkBool(true); }
        if (c == 'f') { expect("false"); return Value::mkBool(false); }
        if (c == 'n') { expect("null"); return Value(); }
        return parse_number();
    }

    void expect(const char* lit) {
        size_t n = std::strlen(lit);
        if (s.compare(i, n, lit) != 0) throw ParseError(std::string("expected ") + lit);
        i += n;
    }

    Value parse_object() {
        Value v = Value::mkObj();
        i++; // '{'
        ws();
        if (i < s.size() && s[i] == '}') { i++; return v; }
        while (true) {
            ws();
            if (i >= s.size() || s[i] != '"') throw ParseError("expected string key");
            std::string key = parse_string();
            ws();
            if (i >= s.size() || s[i] != ':') throw ParseError("expected ':'");
            i++;
            v.obj.emplace_back(std::move(key), parse_value());
            ws();
            if (i < s.size() && s[i] == ',') { i++; continue; }
            if (i < s.size() && s[i] == '}') { i++; break; }
            throw ParseError("expected ',' or '}'");
        }
        return v;
    }

    Value parse_array() {
        Value v = Value::mkArr();
        i++; // '['
        ws();
        if (i < s.size() && s[i] == ']') { i++; return v; }
        while (true) {
            v.arr.push_back(parse_value());
            ws();
            if (i < s.size() && s[i] == ',') { i++; continue; }
            if (i < s.size() && s[i] == ']') { i++; break; }
            throw ParseError("expected ',' or ']'");
        }
        return v;
    }

    std::string parse_string() {
        if (s[i] != '"') throw ParseError("expected '\"'");
        i++;
        std::string out;
        while (true) {
            if (i >= s.size()) throw ParseError("unterminated string");
            char c = s[i++];
            if (c == '"') break;
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) throw ParseError("unterminated escape");
            char e = s[i++];
            switch (e) {
                case '"':  out += '"'; break;
                case '\\': out += '\\'; break;
                case '/':  out += '/'; break;
                case 'b':  out += '\b'; break;
                case 'f':  out += '\f'; break;
                case 'n':  out += '\n'; break;
                case 'r':  out += '\r'; break;
                case 't':  out += '\t'; break;
                case 'u': {
                    uint32_t cp = parse_hex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        i += 2;
                        uint32_t lo = parse_hex4();
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                    }
                    utf8_encode(cp, out);
                    break;
                }
                default: throw ParseError("invalid escape");
            }
        }
        return out;
    }

    uint32_t parse_hex4() {
        if (i + 4 > s.size()) throw ParseError("bad \\u escape");
        uint32_t v = 0;
        for (int k = 0; k < 4; k++) {
            char c = s[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
            else throw ParseError("bad hex digit");
        }
        return v;
    }

    Value parse_number() {
        size_t start = i;
        if (i < s.size() && (s[i] == '-' || s[i] == '+')) i++;
        while (i < s.size() && (std::isdigit((unsigned char)s[i]) || s[i] == '.' ||
               s[i] == 'e' || s[i] == 'E' || s[i] == '-' || s[i] == '+')) i++;
        if (start == i) throw ParseError("invalid value");
        double d = strtod(s.substr(start, i - start).c_str(), nullptr);
        return Value::mkNum(d);
    }
};

inline Value parse(const std::string& src) {
    return Parser(src).parse();
}

} // namespace mj