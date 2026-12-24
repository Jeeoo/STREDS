// Bencode (the BitTorrent data format): parsing plus small encoding helpers.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct BValue {
    enum Type { None, Int, Str, List, Dict };
    Type type = None;
    int64_t i = 0;
    std::string s;
    std::vector<BValue> list;
    std::map<std::string, BValue> dict;

    bool isInt() const { return type == Int; }
    bool isStr() const { return type == Str; }
    bool isList() const { return type == List; }
    bool isDict() const { return type == Dict; }
    int64_t num(int64_t def = 0) const { return type == Int ? i : def; }
    const std::string& str() const;  // "" unless a string
    size_t size() const { return type == List ? list.size() : type == Dict ? dict.size() : 0; }
    const BValue& operator[](const std::string& key) const;  // a None value if missing
    const BValue& at(size_t idx) const;
};

// Parses one value at the start of data. Returns the bytes it used, 0 if invalid.
size_t bdecode(const char* data, size_t len, BValue& out);

namespace benc {
inline std::string str(const std::string& s) { return std::to_string(s.size()) + ":" + s; }
inline std::string num(int64_t v) { return "i" + std::to_string(v) + "e"; }
}  // namespace benc
