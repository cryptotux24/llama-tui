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
#include <limits>

namespace mj {

    enum class Type { Null, Bool, Number, String, Array, Object };

    struct Value;
    using Array = std::vector<Value>;

    struct Value {
        Type type = Type::Null;
        bool b = false;
        double num = 0.0;
        // String payload. For numbers parsed from text this holds the original
        // literal, so large integers (> 2^53) and exact decimals survive a
        // parse -> dump round trip unchanged. Empty for numbers built via mkNum().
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

    // ---------------------------------------------------------------- numeric casts
    //
    // Server-supplied JSON numbers arrive as double. Casting a double that is
    // outside the target type's range (or NaN) to an integer is undefined
    // behaviour and yields garbage on common CPUs. These helpers clamp first,
    // so an absurd value (e.g. 1e30 for a slot count) saturates instead of
    // wrapping to a wrong/negative number.

    // Clamp a double into the long long range and cast. NaN -> 0.
    inline long long clamp_ll(double v) {
        if (std::isnan(v)) return 0;
        // 2^63 is exactly representable as a double; anything >= it (or < -2^63)
        // is outside the long long range and saturates.
        if (v >= 9223372036854775808.0) return std::numeric_limits<long long>::max();
        if (v < -9223372036854775808.0) return std::numeric_limits<long long>::min();
        return (long long)v; // v in [-2^63, 2^63): truncation stays in range
    }

    // Clamp a double into the long range and cast.
    inline long clamp_l(double v) {
        long long x = clamp_ll(v);
        if (x > std::numeric_limits<long>::max()) return std::numeric_limits<long>::max();
        if (x < std::numeric_limits<long>::min()) return std::numeric_limits<long>::min();
        return (long)x;
    }

    // Clamp a double into the int range and cast.
    inline int clamp_i(double v) {
        long long x = clamp_ll(v);
        if (x > std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
        if (x < std::numeric_limits<int>::min()) return std::numeric_limits<int>::min();
        return (int)x;
    }

    // ---------------------------------------------------------------- UTF-8

    // Strict UTF-8 decoder for the sequence starting at s[i].
    // Returns true and sets cp/len for a valid sequence. For anything invalid
    // (stray continuation byte, truncated, overlong, surrogate, > U+10FFFF) it
    // returns false with cp = U+FFFD and len = 1 (consume one byte and go on).
    inline bool utf8_decode(const std::string& s, size_t i, uint32_t& cp, size_t& len) {
        unsigned char c = (unsigned char)s[i];
        cp = 0xFFFD;
        len = 1;
        if (c < 0x80) { cp = c; return true; }
        size_t need;
        uint32_t v, min;
        if ((c & 0xE0) == 0xC0)      { need = 1; v = c & 0x1F; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { need = 2; v = c & 0x0F; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { need = 3; v = c & 0x07; min = 0x10000; }
        else return false;
        if (i + need >= s.size()) return false;
        for (size_t k = 1; k <= need; k++) {
            unsigned char b = (unsigned char)s[i + k];
            if ((b & 0xC0) != 0x80) return false;
            v = (v << 6) | (b & 0x3F);
        }
        if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return false;
        cp = v;
        len = need + 1;
        return true;
    }

    // ---------------------------------------------------------------- Serializer

    // Invalid UTF-8 in the input is replaced by U+FFFD, so the output is always
    // valid JSON text (servers reject requests with broken UTF-8).
    inline void dump_str(const std::string& s, std::string& out) {
        out += '"';
        for (size_t i = 0; i < s.size();) {
            unsigned char c = (unsigned char)s[i];
            if (c >= 0x80) {
                uint32_t cp;
                size_t len;
                if (utf8_decode(s, i, cp, len)) out.append(s, i, len);
                else out += "\xEF\xBF\xBD";
                i += len;
                continue;
            }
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
            i++;
        }
        out += '"';
    }

    inline void dump_number(const Value& v, std::string& out) {
        if (!v.str.empty()) { // original literal from the parser (already validated)
            out += v.str;
            return;
        }
        double d = v.num;
        char buf[64];
        if (!std::isfinite(d)) {
            out += "null"; // NaN / Inf are not representable in JSON
        } else if (d == std::floor(d) && std::fabs(d) < 9007199254740992.0) { // 2^53: exact
            snprintf(buf, sizeof(buf), "%lld", (long long)d);
            out += buf;
        } else {
            // shortest representation that round-trips
            for (int prec = 15; prec <= 17; prec++) {
                snprintf(buf, sizeof(buf), "%.*g", prec, d);
                if (strtod(buf, nullptr) == d) break;
            }
            out += buf;
        }
    }

    inline void dump_into(const Value& v, std::string& out) {
        switch (v.type) {
            case Type::Null:
                out += "null";
                break;
            case Type::Bool:
                out += v.b ? "true" : "false";
                break;
            case Type::Number:
                dump_number(v, out);
                break;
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
        static constexpr int kMaxDepth = 200; // protects the stack from deeply nested input
        // Cap on the total number of parsed values (array elements and object
        // fields). Without it a few-MB body of e.g. "[0,0,0,...]" would build
        // millions of Value nodes and amplify memory by >100x (each node costs
        // ~100 bytes plus vector growth). Legitimate /props, /slots, /tools and
        // chat responses stay far below this; a hostile one is rejected.
        static constexpr size_t kMaxNodes = 1u << 17; // 131072

        const std::string& s;
        size_t i = 0;
        int depth = 0;
        size_t nodes = 0;

        explicit Parser(const std::string& src) : s(src) {}

        struct DepthGuard {
            int& d;
            explicit DepthGuard(int& depth_ref) : d(depth_ref) {
                if (++d > kMaxDepth) {
                    --d;
                    throw ParseError("nesting too deep");
                }
            }
            ~DepthGuard() { --d; }
        };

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
            if (++nodes > kMaxNodes) throw ParseError("too many nodes");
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
            DepthGuard guard(depth);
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
            DepthGuard guard(depth);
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
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            // high surrogate: needs an immediately following \uDC00..\uDFFF
                            bool paired = false;
                            if (i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                                size_t save = i;
                                i += 2;
                                uint32_t lo = parse_hex4();
                                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                    paired = true;
                                } else {
                                    i = save; // not a pair: leave the second escape for the next round
                                }
                            }
                            if (!paired) cp = 0xFFFD;
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            cp = 0xFFFD; // lone low surrogate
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

        bool digit_at(size_t k) const {
            return k < s.size() && s[k] >= '0' && s[k] <= '9';
        }

        // Strict JSON number grammar: -? (0 | [1-9][0-9]*) (. [0-9]+)? ([eE] [+-]? [0-9]+)?
        Value parse_number() {
            size_t start = i;
            if (i < s.size() && s[i] == '-') i++;
            if (i < s.size() && s[i] == '0') {
                i++;
            } else if (i < s.size() && s[i] >= '1' && s[i] <= '9') {
                while (digit_at(i)) i++;
            } else {
                i = start;
                throw ParseError("invalid value");
            }
            if (i < s.size() && s[i] == '.') {
                i++;
                if (!digit_at(i)) throw ParseError("invalid number");
                while (digit_at(i)) i++;
            }
            if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
                i++;
                if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
                if (!digit_at(i)) throw ParseError("invalid number");
                while (digit_at(i)) i++;
            }
            std::string lit = s.substr(start, i - start);
            Value v = Value::mkNum(strtod(lit.c_str(), nullptr));
            v.str = lit; // keep the exact literal (see Value::str)
            return v;
        }
    };

    inline Value parse(const std::string& src) {
        return Parser(src).parse();
    }

} // namespace mj
