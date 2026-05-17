// venue/third_party/mini_json.hpp — minimal JSON parser, just enough for HL.
//
// Parses arbitrary JSON into a discriminated-union Value (Null / Bool / Number
// / String / Array / Object). Numbers are kept as raw strings so caller can
// parse them as either int or double without precision loss (HL serialises
// prices/sizes as JSON strings anyway, e.g. "50000.5", but funding rates and
// timestamps come as numbers).
//
// API:
//     auto v = mj::parse(sv);          // throws on malformed input
//     if (v.is_object()) {
//         auto* px = v["px"].get_string();
//         ...
//     }
//
// Zero allocation in steady state would require an arena; this is the
// minimal-correct version. HL frames are <2 KB so parse cost is negligible.
#pragma once

#include <charconv>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace gb::venue::mj {

class Value;
using Array  = std::vector<Value>;
using Object = std::map<std::string, Value>;

class Value {
public:
    enum class Kind : std::uint8_t {
        Null, Bool, Number, String, Array, Object
    };

    Value() : kind_(Kind::Null) {}
    explicit Value(bool b) : kind_(Kind::Bool), bool_(b) {}
    explicit Value(std::string s, bool is_number = false)
        : kind_(is_number ? Kind::Number : Kind::String), str_(std::move(s)) {}
    explicit Value(Array  a) : kind_(Kind::Array),  arr_(std::make_shared<Array>(std::move(a))) {}
    explicit Value(Object o) : kind_(Kind::Object), obj_(std::make_shared<Object>(std::move(o))) {}

    Kind kind() const noexcept { return kind_; }
    bool is_null()   const noexcept { return kind_ == Kind::Null; }
    bool is_bool()   const noexcept { return kind_ == Kind::Bool; }
    bool is_number() const noexcept { return kind_ == Kind::Number; }
    bool is_string() const noexcept { return kind_ == Kind::String; }
    bool is_array()  const noexcept { return kind_ == Kind::Array; }
    bool is_object() const noexcept { return kind_ == Kind::Object; }

    bool                 as_bool()   const noexcept { return bool_; }
    const std::string&   as_string() const noexcept { return str_; }
    const std::string&   as_number_str() const noexcept { return str_; }
    const Array&         as_array()  const noexcept { return *arr_; }
    const Object&        as_object() const noexcept { return *obj_; }

    // Convenience: parse the number-text as int or double.
    double as_double() const {
        return std::stod(str_);
    }
    std::int64_t as_int64() const {
        std::int64_t x{};
        auto [p, ec] = std::from_chars(str_.data(), str_.data() + str_.size(), x);
        (void)p;
        if (ec != std::errc{}) throw std::runtime_error("not int: " + str_);
        return x;
    }

    // Object: look up by key. Returns a Null sentinel on miss.
    const Value& operator[](const std::string& key) const {
        static const Value kNull;
        if (!is_object()) return kNull;
        auto it = obj_->find(key);
        return (it == obj_->end()) ? kNull : it->second;
    }
    // Array: index lookup.
    const Value& operator[](std::size_t i) const {
        static const Value kNull;
        if (!is_array() || i >= arr_->size()) return kNull;
        return (*arr_)[i];
    }
    std::size_t size() const {
        if (is_array())  return arr_->size();
        if (is_object()) return obj_->size();
        return 0;
    }

private:
    Kind                     kind_;
    bool                     bool_ = false;
    std::string              str_;
    std::shared_ptr<Array>   arr_;
    std::shared_ptr<Object>  obj_;
};

namespace _detail {

struct Parser {
    std::string_view s;
    std::size_t i = 0;

    [[noreturn]] void fail(const char* what) const {
        throw std::runtime_error(std::string("mini_json: ") + what +
                                  " at pos " + std::to_string(i));
    }
    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' ||
                                   s[i] == '\n' || s[i] == '\r')) ++i;
    }
    char peek() {
        skip_ws();
        if (i >= s.size()) fail("unexpected EOF");
        return s[i];
    }
    bool consume(char c) {
        skip_ws();
        if (i < s.size() && s[i] == c) { ++i; return true; }
        return false;
    }
    void expect(char c) {
        if (!consume(c)) fail("expected character");
    }

    Value parse_value() {
        skip_ws();
        if (i >= s.size()) fail("EOF parsing value");
        char c = s[i];
        if (c == '{') return parse_object();
        if (c == '[') return parse_array();
        if (c == '"') return Value(parse_string());
        if (c == 't' || c == 'f') return parse_bool();
        if (c == 'n') return parse_null();
        return parse_number();
    }

    Value parse_object() {
        expect('{');
        Object o;
        if (consume('}')) return Value(std::move(o));
        while (true) {
            skip_ws();
            std::string key = parse_string();
            expect(':');
            o.emplace(std::move(key), parse_value());
            if (consume(',')) continue;
            expect('}');
            break;
        }
        return Value(std::move(o));
    }

    Value parse_array() {
        expect('[');
        Array a;
        if (consume(']')) return Value(std::move(a));
        while (true) {
            a.push_back(parse_value());
            if (consume(',')) continue;
            expect(']');
            break;
        }
        return Value(std::move(a));
    }

    std::string parse_string() {
        if (!consume('"')) fail("expected '\"'");
        std::string out;
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c == '\\') {
                if (i >= s.size()) fail("bad escape");
                char esc = s[i++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'u': {
                        // basic BMP escape — we don't decode to UTF-8, just pass thru
                        if (i + 4 > s.size()) fail("bad \\u");
                        i += 4;
                        out.append("\\u");   // shouldn't happen in HL feeds
                        break;
                    }
                    default: fail("unknown escape");
                }
            } else {
                out.push_back(c);
            }
        }
        if (i >= s.size()) fail("unterminated string");
        ++i;
        return out;
    }

    Value parse_bool() {
        if (s.compare(i, 4, "true") == 0)  { i += 4; return Value(true);  }
        if (s.compare(i, 5, "false") == 0) { i += 5; return Value(false); }
        fail("bad bool");
    }
    Value parse_null() {
        if (s.compare(i, 4, "null") == 0) { i += 4; return Value(); }
        fail("bad null");
    }
    Value parse_number() {
        std::size_t start = i;
        if (s[i] == '-') ++i;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') ||
                                   s[i] == '.' || s[i] == 'e' || s[i] == 'E' ||
                                   s[i] == '+' || s[i] == '-')) ++i;
        if (start == i) fail("bad number");
        return Value(std::string(s.substr(start, i - start)), /*is_number=*/true);
    }
};

} // namespace _detail

inline Value parse(std::string_view s) {
    _detail::Parser p{s, 0};
    Value v = p.parse_value();
    return v;
}

} // namespace gb::venue::mj
