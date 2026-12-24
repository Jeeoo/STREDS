#include "json.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static const Json kNull;

const Json& Json::operator[](const char* key) const {
    if (type != Object) return kNull;
    for (const auto& kv : obj)
        if (kv.first == key) return kv.second;
    return kNull;
}

const Json& Json::operator[](size_t i) const {
    if (type != Array || i >= arr.size()) return kNull;
    return arr[i];
}

namespace {

struct Parser {
    const char* p;
    const char* end;
    int depth = 0;

    void ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    }

    bool lit(const char* word) {
        size_t len = strlen(word);
        if ((size_t)(end - p) < len || memcmp(p, word, len) != 0) return false;
        p += len;
        return true;
    }

    static void utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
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

    bool hex4(unsigned& v) {
        if (end - p < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }

    bool string(std::string& out) {
        if (p >= end || *p != '"') return false;
        ++p;
        while (p < end) {
            char c = *p++;
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (p >= end) return false;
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
                    unsigned cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        p += 2;
                        unsigned lo;
                        if (!hex4(lo)) return false;
                        if (lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else { utf8(out, 0xFFFD); cp = lo; }
                    }
                    utf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool value(Json& v) {
        if (++depth > 64) return false;
        ws();
        if (p >= end) return false;
        bool ok = true;
        switch (*p) {
            case '{': {
                ++p;
                v.type = Json::Object;
                ws();
                if (p < end && *p == '}') { ++p; break; }
                for (;;) {
                    ws();
                    std::string key;
                    if (!string(key)) { ok = false; break; }
                    ws();
                    if (p >= end || *p != ':') { ok = false; break; }
                    ++p;
                    v.obj.emplace_back(std::move(key), Json());
                    if (!value(v.obj.back().second)) { ok = false; break; }
                    ws();
                    if (p < end && *p == ',') { ++p; continue; }
                    if (p < end && *p == '}') { ++p; break; }
                    ok = false;
                    break;
                }
                break;
            }
            case '[': {
                ++p;
                v.type = Json::Array;
                ws();
                if (p < end && *p == ']') { ++p; break; }
                for (;;) {
                    v.arr.emplace_back();
                    if (!value(v.arr.back())) { ok = false; break; }
                    ws();
                    if (p < end && *p == ',') { ++p; continue; }
                    if (p < end && *p == ']') { ++p; break; }
                    ok = false;
                    break;
                }
                break;
            }
            case '"':
                v.type = Json::String;
                ok = string(v.s);
                break;
            case 't': v.type = Json::Bool; v.b = true; ok = lit("true"); break;
            case 'f': v.type = Json::Bool; v.b = false; ok = lit("false"); break;
            case 'n': v.type = Json::Null; ok = lit("null"); break;
            default: {
                char* stop = nullptr;
                std::string num;
                while (p < end && strchr("+-0123456789.eE", *p)) num += *p++;
                v.type = Json::Number;
                v.n = strtod(num.c_str(), &stop);
                ok = !num.empty() && stop && *stop == '\0';
            }
        }
        --depth;
        return ok;
    }
};

}  // namespace

bool Json::parse(const std::string& text, Json& out) {
    out = Json();
    Parser ps{text.data(), text.data() + text.size()};
    if (!ps.value(out)) return false;
    ps.ws();
    return ps.p == ps.end;
}

bool Json::parseAt(const std::string& text, size_t at, Json& out) {
    out = Json();
    if (at >= text.size()) return false;
    Parser ps{text.data() + at, text.data() + text.size()};
    return ps.value(out);
}

std::string Json::quote(const std::string& v) {
    std::string out = "\"";
    for (unsigned char c : v) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
        }
    }
    return out + "\"";
}

static void dumpTo(const Json& j, std::string& out) {
    switch (j.type) {
        case Json::Null: out += "null"; break;
        case Json::Bool: out += j.b ? "true" : "false"; break;
        case Json::Number: {
            char buf[32];
            if (j.n == (double)(long long)j.n && j.n > -1e15 && j.n < 1e15) snprintf(buf, sizeof buf, "%lld", (long long)j.n);
            else snprintf(buf, sizeof buf, "%.17g", j.n);
            out += buf;
            break;
        }
        case Json::String: out += Json::quote(j.s); break;
        case Json::Array:
            out += '[';
            for (size_t i = 0; i < j.arr.size(); ++i) {
                if (i) out += ',';
                dumpTo(j.arr[i], out);
            }
            out += ']';
            break;
        case Json::Object:
            out += '{';
            for (size_t i = 0; i < j.obj.size(); ++i) {
                if (i) out += ',';
                out += Json::quote(j.obj[i].first);
                out += ':';
                dumpTo(j.obj[i].second, out);
            }
            out += '}';
            break;
    }
}

std::string Json::dump() const {
    std::string out;
    dumpTo(*this, out);
    return out;
}
