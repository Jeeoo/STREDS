// Minimal JSON DOM + parser (no exceptions; parse() returns false on error).
#pragma once
#include <string>
#include <utility>
#include <vector>

class Json {
public:
    enum Type { Null, Bool, Number, String, Array, Object };

    Type type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;

    static bool parse(const std::string& text, Json& out);
    // Only the value starting at text[at] (what follows it is left alone): one part of a big answer.
    static bool parseAt(const std::string& text, size_t at, Json& out);

    bool isNull() const { return type == Null; }
    bool isString() const { return type == String; }
    bool isArray() const { return type == Array; }
    bool isObject() const { return type == Object; }

    // Lookups never fail: missing keys / indices return a shared null value.
    const Json& operator[](const char* key) const;
    const Json& operator[](size_t i) const;
    size_t size() const { return type == Array ? arr.size() : type == Object ? obj.size() : 0; }

    std::string str(const std::string& def = "") const { return type == String ? s : def; }
    double num(double def = 0) const { return type == Number ? n : def; }
    bool boolean(bool def = false) const { return type == Bool ? b : def; }

    // Serialise a string as a JSON string literal (used for request bodies).
    static std::string quote(const std::string& v);
    std::string dump() const;  // compact JSON text
};
