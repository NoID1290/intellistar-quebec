#pragma once
// Fast, zero-dependency RFC 8259 JSON parser & serializer for C++20.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace json {

struct Value;
using Array = std::vector<Value>;
using Object = std::map<std::string, Value>;

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    Array arr;
    Object obj;

    Value() = default;
    Value(std::nullptr_t) : type(Type::Null) {}
    Value(bool v) : type(Type::Bool), b(v) {}
    Value(int v) : type(Type::Number), num(static_cast<double>(v)) {}
    Value(int64_t v) : type(Type::Number), num(static_cast<double>(v)) {}
    Value(double v) : type(Type::Number), num(v) {}
    Value(const char* v) : type(Type::String), str(v ? v : "") {}
    Value(std::string v) : type(Type::String), str(std::move(v)) {}
    Value(Array v) : type(Type::Array), arr(std::move(v)) {}
    Value(Object v) : type(Type::Object), obj(std::move(v)) {}

    static Value array() { Value v; v.type = Type::Array; return v; }
    static Value object() { Value v; v.type = Type::Object; return v; }

    bool isNull() const { return type == Type::Null; }
    bool isBool() const { return type == Type::Bool; }
    bool isNumber() const { return type == Type::Number; }
    bool isString() const { return type == Type::String; }
    bool isArray() const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }

    bool asBool(bool def = false) const {
        if (type == Type::Bool) return b;
        if (type == Type::Number) return num != 0.0;
        if (type == Type::String) return str == "true" || str == "1";
        return def;
    }

    double asNumber(double def = 0.0) const {
        if (type == Type::Number) return std::isfinite(num) ? num : def;
        if (type == Type::String && !str.empty()) {
            char* end = nullptr;
            double v = std::strtod(str.c_str(), &end);
            if (end && end != str.c_str() && std::isfinite(v)) return v;
        }
        return def;
    }

    int asInt(int def = 0) const {
        if (type == Type::Number) return static_cast<int>(std::llround(num));
        if (type == Type::String && !str.empty()) {
            char* end = nullptr;
            double v = std::strtod(str.c_str(), &end);
            if (end && end != str.c_str() && std::isfinite(v)) return static_cast<int>(std::llround(v));
        }
        return def;
    }

    int64_t asInt64(int64_t def = 0) const {
        if (type == Type::Number) return static_cast<int64_t>(std::llround(num));
        if (type == Type::String && !str.empty()) {
            char* end = nullptr;
            long long v = std::strtoll(str.c_str(), &end, 10);
            if (end && end != str.c_str()) return static_cast<int64_t>(v);
        }
        return def;
    }

    std::string asString(const std::string& def = "") const {
        if (type == Type::String) return str;
        if (type == Type::Number) {
            if (std::floor(num) == num && std::fabs(num) < 1e15) {
                return std::to_string(static_cast<int64_t>(num));
            }
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.6g", num);
            return std::string(buf);
        }
        if (type == Type::Bool) return b ? "true" : "false";
        return def;
    }

    bool has(const std::string& key) const {
        return type == Type::Object && obj.find(key) != obj.end();
    }

    const Value& get(const std::string& key) const {
        static const Value kNull;
        if (type != Type::Object) return kNull;
        auto it = obj.find(key);
        return it == obj.end() ? kNull : it->second;
    }

    const Value& at(size_t idx) const {
        static const Value kNull;
        if (type != Type::Array || idx >= arr.size()) return kNull;
        return arr[idx];
    }

    size_t size() const {
        if (type == Type::Array) return arr.size();
        if (type == Type::Object) return obj.size();
        return 0;
    }

    Value& operator[](const std::string& key) {
        if (type != Type::Object) { type = Type::Object; obj.clear(); }
        return obj[key];
    }

    void push(Value v) {
        if (type != Type::Array) { type = Type::Array; arr.clear(); }
        arr.push_back(std::move(v));
    }

    std::string dump() const {
        std::string out;
        dumpTo(out);
        return out;
    }

    void dumpTo(std::string& out) const {
        switch (type) {
            case Type::Null: out += "null"; break;
            case Type::Bool: out += (b ? "true" : "false"); break;
            case Type::Number: {
                if (!std::isfinite(num)) { out += "null"; break; }
                if (std::floor(num) == num && std::fabs(num) < 1e15) {
                    out += std::to_string(static_cast<int64_t>(num));
                } else {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "%.12g", num);
                    out += buf;
                }
                break;
            }
            case Type::String: {
                out.push_back('"');
                for (unsigned char c : str) {
                    switch (c) {
                        case '"': out += "\\\""; break;
                        case '\\': out += "\\\\"; break;
                        case '\b': out += "\\b"; break;
                        case '\f': out += "\\f"; break;
                        case '\n': out += "\\n"; break;
                        case '\r': out += "\\r"; break;
                        case '\t': out += "\\t"; break;
                        default:
                            if (c < 0x20) {
                                char buf[8];
                                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                                out += buf;
                            } else {
                                out.push_back(static_cast<char>(c));
                            }
                    }
                }
                out.push_back('"');
                break;
            }
            case Type::Array: {
                out.push_back('[');
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (i) out.push_back(',');
                    arr[i].dumpTo(out);
                }
                out.push_back(']');
                break;
            }
            case Type::Object: {
                out.push_back('{');
                bool first = true;
                for (const auto& [k, v] : obj) {
                    if (!first) out.push_back(',');
                    first = false;
                    Value(k).dumpTo(out);
                    out.push_back(':');
                    v.dumpTo(out);
                }
                out.push_back('}');
                break;
            }
        }
    }
};

class Parser {
    const char* s_;
    size_t n_;
    size_t p_ = 0;

    void skipWs() {
        while (p_ < n_ && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\r' || s_[p_] == '\n')) ++p_;
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    uint32_t parseHex4() {
        if (p_ + 4 > n_) return 0;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[p_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (c - '0');
            else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
        }
        return v;
    }

    std::string parseString() {
        std::string out;
        if (p_ >= n_ || s_[p_] != '"') return out;
        ++p_;
        while (p_ < n_) {
            char c = s_[p_++];
            if (c == '"') return out;
            if (c == '\\' && p_ < n_) {
                char e = s_[p_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = parseHex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF && p_ + 2 <= n_ && s_[p_] == '\\' && s_[p_ + 1] == 'u') {
                            p_ += 2;
                            uint32_t lo = parseHex4();
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            }
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    Value parseNumber() {
        size_t start = p_;
        if (p_ < n_ && s_[p_] == '-') ++p_;
        while (p_ < n_ && s_[p_] >= '0' && s_[p_] <= '9') ++p_;
        if (p_ < n_ && s_[p_] == '.') {
            ++p_;
            while (p_ < n_ && s_[p_] >= '0' && s_[p_] <= '9') ++p_;
        }
        if (p_ < n_ && (s_[p_] == 'e' || s_[p_] == 'E')) {
            ++p_;
            if (p_ < n_ && (s_[p_] == '+' || s_[p_] == '-')) ++p_;
            while (p_ < n_ && s_[p_] >= '0' && s_[p_] <= '9') ++p_;
        }
        std::string tmp(s_ + start, p_ - start);
        return Value(std::strtod(tmp.c_str(), nullptr));
    }

    Value parseArray() {
        Value v = Value::array();
        ++p_; // '['
        skipWs();
        if (p_ < n_ && s_[p_] == ']') { ++p_; return v; }
        while (p_ < n_) {
            skipWs();
            v.arr.push_back(parseValue());
            skipWs();
            if (p_ < n_ && s_[p_] == ',') { ++p_; continue; }
            if (p_ < n_ && s_[p_] == ']') { ++p_; break; }
            break;
        }
        return v;
    }

    Value parseObject() {
        Value v = Value::object();
        ++p_; // '{'
        skipWs();
        if (p_ < n_ && s_[p_] == '}') { ++p_; return v; }
        while (p_ < n_) {
            skipWs();
            if (p_ >= n_ || s_[p_] != '"') break;
            std::string key = parseString();
            skipWs();
            if (p_ < n_ && s_[p_] == ':') ++p_;
            skipWs();
            v.obj[std::move(key)] = parseValue();
            skipWs();
            if (p_ < n_ && s_[p_] == ',') { ++p_; continue; }
            if (p_ < n_ && s_[p_] == '}') { ++p_; break; }
            break;
        }
        return v;
    }

public:
    Parser(std::string_view sv) : s_(sv.data()), n_(sv.size()) {
        // Strip UTF-8 BOM if present
        if (n_ >= 3 && (unsigned char)s_[0] == 0xEF && (unsigned char)s_[1] == 0xBB && (unsigned char)s_[2] == 0xBF) {
            p_ = 3;
        }
    }

    Value parseValue() {
        skipWs();
        if (p_ >= n_) return Value();
        char c = s_[p_];
        if (c == '{') return parseObject();
        if (c == '[') return parseArray();
        if (c == '"') return Value(parseString());
        if (c == 't' && p_ + 4 <= n_ && std::memcmp(s_ + p_, "true", 4) == 0) { p_ += 4; return Value(true); }
        if (c == 'f' && p_ + 5 <= n_ && std::memcmp(s_ + p_, "false", 5) == 0) { p_ += 5; return Value(false); }
        if (c == 'n' && p_ + 4 <= n_ && std::memcmp(s_ + p_, "null", 4) == 0) { p_ += 4; return Value(nullptr); }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
        return Value();
    }
};

inline Value parse(std::string_view sv) {
    Parser parser(sv);
    return parser.parseValue();
}

inline Value parseFile(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return Value();
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parse(oss.str());
}

} // namespace json
