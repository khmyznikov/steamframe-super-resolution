#include "json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace sfhud {

namespace {

struct Parser {
    const char* p;
    const char* end;
    std::string err;
    int depth = 0;

    void ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    }
    bool fail(const char* msg) {
        if (err.empty()) err = msg;
        return false;
    }
    static void putUtf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool hex4(uint32_t& v) {
        if (end - p < 4) return fail("short \\u escape");
        v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return fail("bad \\u escape");
        }
        return true;
    }
    bool str(std::string& out) {
        if (p >= end || *p != '"') return fail("expected string");
        ++p;
        while (p < end && *p != '"') {
            char c = *p++;
            if (c != '\\') { out += c; continue; }
            if (p >= end) return fail("bad escape");
            char e = *p++;
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        p += 2;
                        uint32_t lo = 0;
                        if (!hex4(lo)) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    putUtf8(out, cp);
                    break;
                }
                default: return fail("bad escape");
            }
        }
        if (p >= end) return fail("unterminated string");
        ++p;
        return true;
    }
    bool value(Json& out) {
        if (++depth > 256) return fail("nesting too deep");
        ws();
        if (p >= end) return fail("unexpected end");
        bool ok = true;
        char c = *p;
        if (c == '{') {
            ++p;
            out = Json::object();
            ws();
            if (p < end && *p == '}') { ++p; --depth; return true; }
            while (ok) {
                ws();
                std::string key;
                if (!str(key)) return false;
                ws();
                if (p >= end || *p != ':') return fail("expected ':'");
                ++p;
                Json v;
                if (!value(v)) return false;
                out.set(key, std::move(v));
                ws();
                if (p < end && *p == ',') { ++p; continue; }
                if (p < end && *p == '}') { ++p; break; }
                return fail("expected ',' or '}'");
            }
        } else if (c == '[') {
            ++p;
            out = Json::array();
            ws();
            if (p < end && *p == ']') { ++p; --depth; return true; }
            while (ok) {
                Json v;
                if (!value(v)) return false;
                out.push(std::move(v));
                ws();
                if (p < end && *p == ',') { ++p; continue; }
                if (p < end && *p == ']') { ++p; break; }
                return fail("expected ',' or ']'");
            }
        } else if (c == '"') {
            std::string s;
            if (!str(s)) return false;
            out = Json::string(std::move(s));
        } else if (c == 't' && end - p >= 4 && std::string(p, 4) == "true") {
            p += 4;
            out = Json::boolean(true);
        } else if (c == 'f' && end - p >= 5 && std::string(p, 5) == "false") {
            p += 5;
            out = Json::boolean(false);
        } else if (c == 'n' && end - p >= 4 && std::string(p, 4) == "null") {
            p += 4;
            out = Json();
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            std::string num;
            while (p < end && (std::strchr("+-0123456789.eE", *p) != nullptr)) num += *p++;
            char* stop = nullptr;
            double v = std::strtod(num.c_str(), &stop);
            if (!stop || *stop) return fail("bad number");
            out = Json::number(v);
        } else {
            return fail("unexpected character");
        }
        --depth;
        return true;
    }
};

const Json& nullJson() {
    static const Json n;
    return n;
}

}  // namespace

bool Json::parse(const std::string& text, Json& out, std::string* err) {
    Parser ps{text.data(), text.data() + text.size(), {}};
    Json v;
    bool ok = ps.value(v);
    if (ok) {
        ps.ws();
        if (ps.p != ps.end) ok = ps.fail("trailing characters");
    }
    if (!ok) {
        if (err) *err = ps.err;
        return false;
    }
    out = std::move(v);
    return true;
}

double Json::asNumber(double def) const {
    if (type_ == Number) return n_;
    if (type_ == Bool) return b_ ? 1.0 : 0.0;
    if (type_ == String) {
        char* stop = nullptr;
        double v = std::strtod(s_.c_str(), &stop);
        if (stop && stop != s_.c_str()) return v;
    }
    return def;
}

bool Json::asBool(bool def) const {
    if (type_ == Bool) return b_;
    if (type_ == Number) return n_ != 0.0;
    return def;
}

std::string Json::asString(const std::string& def) const {
    if (type_ == String) return s_;
    if (type_ == Number) {
        char buf[64];
        if (std::fabs(n_ - std::round(n_)) < 1e-9 && std::fabs(n_) < 9e15) {
            std::snprintf(buf, sizeof(buf), "%.0f", n_);
        } else {
            for (int prec = 1; prec <= 17; ++prec) {  // shortest round-trip representation
                std::snprintf(buf, sizeof(buf), "%.*g", prec, n_);
                if (std::strtod(buf, nullptr) == n_) break;
            }
        }
        return buf;
    }
    if (type_ == Bool) return b_ ? "true" : "false";
    return def;
}

const Json& Json::get(const std::string& key) const {
    if (type_ != Object) return nullJson();
    for (const auto& kv : obj_)
        if (kv.first == key) return kv.second;
    return nullJson();
}

bool Json::has(const std::string& key) const {
    if (type_ != Object) return false;
    for (const auto& kv : obj_)
        if (kv.first == key) return true;
    return false;
}

Json& Json::set(const std::string& key, Json v) {
    if (type_ == Null) type_ = Object;
    for (auto& kv : obj_) {
        if (kv.first == key) {
            kv.second = std::move(v);
            return kv.second;
        }
    }
    obj_.emplace_back(key, std::move(v));
    return obj_.back().second;
}

bool Json::erase(const std::string& key) {
    if (type_ != Object) return false;
    for (auto it = obj_.begin(); it != obj_.end(); ++it) {
        if (it->first == key) {
            obj_.erase(it);
            return true;
        }
    }
    return false;
}

const Json& Json::at(size_t i) const {
    if (type_ == Array && i < arr_.size()) return arr_[i];
    if (type_ == Object && i < obj_.size()) return obj_[i].second;
    return nullJson();
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
    return out;
}

void Json::dumpTo(std::string& out, int indent, int depth) const {
    auto nl = [&](int d) {
        if (indent < 0) return;
        out += '\n';
        out.append(static_cast<size_t>(indent * d), ' ');
    };
    switch (type_) {
        case Null: out += "null"; break;
        case Bool: out += b_ ? "true" : "false"; break;
        case Number: out += asString(); break;
        case String: out += jsonEscape(s_); break;
        case Array:
            out += '[';
            for (size_t i = 0; i < arr_.size(); ++i) {
                if (i) out += ',';
                nl(depth + 1);
                arr_[i].dumpTo(out, indent, depth + 1);
            }
            if (!arr_.empty()) nl(depth);
            out += ']';
            break;
        case Object:
            out += '{';
            for (size_t i = 0; i < obj_.size(); ++i) {
                if (i) out += ',';
                nl(depth + 1);
                out += jsonEscape(obj_[i].first);
                out += indent < 0 ? ":" : ": ";
                obj_[i].second.dumpTo(out, indent, depth + 1);
            }
            if (!obj_.empty()) nl(depth);
            out += '}';
            break;
    }
}

std::string Json::dump(int indent) const {
    std::string out;
    dumpTo(out, indent, 0);
    return out;
}

}  // namespace sfhud
