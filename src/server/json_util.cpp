#include "server/json_util.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace cls {

namespace {

void write_escaped(std::string& out, const std::string& s) {
    out.push_back('"');
    for (unsigned char c : s) {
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
                    std::snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c));
                    out += buf;
                } else {
                    out.push_back(char(c));
                }
        }
    }
    out.push_back('"');
}

void stringify_impl(const JsonValue& v, std::string& out, bool pretty, int indent) {
    auto add_indent = [&](int lvl) {
        if (pretty) out.append(size_t(lvl * 2), ' ');
    };
    switch (v.type) {
        case JsonValue::Type::kNull:
            out += "null";
            break;
        case JsonValue::Type::kBool:
            out += v.bool_val ? "true" : "false";
            break;
        case JsonValue::Type::kNumber: {
            if (!std::isfinite(v.num_val)) {
                out += "0";
            } else if (std::floor(v.num_val) == v.num_val && std::fabs(v.num_val) < 9e15) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v.num_val));
                out += buf;
            } else {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.6g", v.num_val);
                out += buf;
            }
            break;
        }
        case JsonValue::Type::kString:
            write_escaped(out, v.str_val);
            break;
        case JsonValue::Type::kArray: {
            out.push_back('[');
            if (!v.arr_val.empty()) {
                if (pretty) out.push_back('\n');
                for (size_t i = 0; i < v.arr_val.size(); ++i) {
                    add_indent(indent + 1);
                    stringify_impl(v.arr_val[i], out, pretty, indent + 1);
                    if (i + 1 < v.arr_val.size()) out.push_back(',');
                    if (pretty) out.push_back('\n');
                }
                add_indent(indent);
            }
            out.push_back(']');
            break;
        }
        case JsonValue::Type::kObject: {
            out.push_back('{');
            if (!v.obj_val.empty()) {
                if (pretty) out.push_back('\n');
                size_t i = 0;
                for (const auto& [k, val] : v.obj_val) {
                    add_indent(indent + 1);
                    write_escaped(out, k);
                    out += pretty ? ": " : ":";
                    stringify_impl(val, out, pretty, indent + 1);
                    if (++i < v.obj_val.size()) out.push_back(',');
                    if (pretty) out.push_back('\n');
                }
                add_indent(indent);
            }
            out.push_back('}');
            break;
        }
    }
}

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    bool parse(JsonValue& out) {
        skip_ws();
        if (!parse_value(out)) return false;
        skip_ws();
        return pos_ == s_.size();
    }

private:
    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool parse_value(JsonValue& out) {
        skip_ws();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{' || c == '[') {
            // Bound recursion so a corrupted / hostile state file cannot overflow the stack.
            if (depth_ >= kMaxDepth) return false;
            ++depth_;
            const bool ok = (c == '{') ? parse_object(out) : parse_array(out);
            --depth_;
            return ok;
        }
        if (c == '"') {
            std::string str;
            if (!parse_string(str)) return false;
            out = JsonValue::make_string(std::move(str));
            return true;
        }
        if (c == 't' && s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = JsonValue::make_bool(true);
            return true;
        }
        if (c == 'f' && s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = JsonValue::make_bool(false);
            return true;
        }
        if (c == 'n' && s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out = JsonValue::make_null();
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parse_number(out);
        }
        return false;
    }

    bool read_hex4(unsigned& v) {
        if (pos_ + 4 > s_.size()) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = s_[pos_++];
            v <<= 4;
            if (h >= '0' && h <= '9') v |= unsigned(h - '0');
            else if (h >= 'a' && h <= 'f') v |= unsigned(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') v |= unsigned(h - 'A' + 10);
            else return false;
        }
        return true;
    }

    static void append_utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out.push_back(char(cp));
        } else if (cp < 0x800) {
            out.push_back(char(0xC0 | (cp >> 6)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(char(0xE0 | (cp >> 12)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(char(0xF0 | (cp >> 18)));
            out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_string(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                const char esc = s_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        unsigned cp = 0;
                        if (!read_hex4(cp)) return false;
                        // Combine UTF-16 surrogate pairs (emoji in channel/device names) into one
                        // 4-byte UTF-8 sequence instead of two invalid 3-byte halves.
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 6 <= s_.size() && s_[pos_] == '\\' &&
                            s_[pos_ + 1] == 'u') {
                            const size_t save = pos_;
                            pos_ += 2;
                            unsigned lo = 0;
                            if (read_hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            } else {
                                pos_ = save;
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_number(JsonValue& out) {
        const char* start = s_.c_str() + pos_;
        char* end = nullptr;
        const double val = std::strtod(start, &end);
        if (end == start) return false;
        pos_ = size_t(end - s_.c_str());
        out = JsonValue::make_number(val);
        return true;
    }

    bool parse_array(JsonValue& out) {
        ++pos_;
        out = JsonValue::make_array();
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            JsonValue elem;
            if (!parse_value(elem)) return false;
            out.arr_val.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
        }
        return false;
    }

    bool parse_object(JsonValue& out) {
        ++pos_;
        out = JsonValue::make_object();
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!parse_value(val)) return false;
            out.obj_val[std::move(key)] = std::move(val);
            skip_ws();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
        }
        return false;
    }

    static constexpr int kMaxDepth = 64;
    const std::string& s_;
    size_t pos_ = 0;
    int depth_ = 0;
};

}  // namespace

std::string json_stringify(const JsonValue& v, bool pretty) {
    std::string out;
    out.reserve(4096);
    stringify_impl(v, out, pretty, 0);
    return out;
}

bool json_parse(const std::string& text, JsonValue& out) {
    Parser p(text);
    return p.parse(out);
}

}  // namespace cls
