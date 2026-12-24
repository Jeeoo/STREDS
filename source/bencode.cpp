#include "bencode.h"

static const BValue kNone;
static const std::string kEmpty;

const std::string& BValue::str() const { return type == Str ? s : kEmpty; }

const BValue& BValue::operator[](const std::string& key) const {
    if (type != Dict) return kNone;
    auto it = dict.find(key);
    return it == dict.end() ? kNone : it->second;
}

const BValue& BValue::at(size_t idx) const { return type == List && idx < list.size() ? list[idx] : kNone; }

static size_t parse(const char* p, size_t len, BValue& out, int depth) {
    if (len == 0 || depth > 32) return 0;
    char c = p[0];
    if (c == 'i') {
        size_t k = 1;
        bool neg = false;
        if (k < len && p[k] == '-') { neg = true; ++k; }
        size_t start = k;
        int64_t v = 0;
        while (k < len && p[k] >= '0' && p[k] <= '9') v = v * 10 + (p[k++] - '0');
        if (k == start || k >= len || p[k] != 'e') return 0;
        out.type = BValue::Int;
        out.i = neg ? -v : v;
        return k + 1;
    }
    if (c >= '0' && c <= '9') {
        size_t k = 0;
        size_t n = 0;
        while (k < len && p[k] >= '0' && p[k] <= '9') {
            n = n * 10 + (p[k++] - '0');
            if (n > len) return 0;
        }
        if (k >= len || p[k] != ':') return 0;
        ++k;
        if (n > len - k) return 0;
        out.type = BValue::Str;
        out.s.assign(p + k, n);
        return k + n;
    }
    if (c == 'l' || c == 'd') {
        out.type = c == 'l' ? BValue::List : BValue::Dict;
        size_t k = 1;
        while (k < len && p[k] != 'e') {
            if (c == 'l') {
                out.list.emplace_back();
                size_t used = parse(p + k, len - k, out.list.back(), depth + 1);
                if (!used) return 0;
                k += used;
            } else {
                BValue key;
                size_t used = parse(p + k, len - k, key, depth + 1);
                if (!used || key.type != BValue::Str) return 0;
                k += used;
                BValue& v = out.dict[key.s];
                used = parse(p + k, len - k, v, depth + 1);
                if (!used) return 0;
                k += used;
            }
        }
        if (k >= len) return 0;
        return k + 1;
    }
    return 0;
}

size_t bdecode(const char* data, size_t len, BValue& out) {
    out = BValue();
    return parse(data, len, out, 0);
}
