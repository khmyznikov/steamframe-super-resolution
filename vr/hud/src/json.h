// Tiny dependency-free JSON DOM (parse + serialize) used for layer telemetry, steamvr.vrsettings,
// openvr_api.json, Steam CEF DevTools responses and the shared toolkit_profiles.json database.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace sfhud {

class Json {
public:
    enum Type { Null, Bool, Number, String, Array, Object };

    Json() = default;
    static Json boolean(bool v) { Json j; j.type_ = Bool; j.b_ = v; return j; }
    static Json number(double v) { Json j; j.type_ = Number; j.n_ = v; return j; }
    static Json string(std::string v) { Json j; j.type_ = String; j.s_ = std::move(v); return j; }
    static Json array() { Json j; j.type_ = Array; return j; }
    static Json object() { Json j; j.type_ = Object; return j; }

    // Returns false (and fills err) on malformed input.
    static bool parse(const std::string& text, Json& out, std::string* err = nullptr);

    Type type() const { return type_; }
    bool isNull() const { return type_ == Null; }
    bool isObject() const { return type_ == Object; }
    bool isArray() const { return type_ == Array; }
    bool isString() const { return type_ == String; }
    bool isNumber() const { return type_ == Number; }
    bool isBool() const { return type_ == Bool; }

    double asNumber(double def = 0.0) const;
    bool asBool(bool def = false) const;
    std::string asString(const std::string& def = std::string()) const;

    // Object access. get() returns a shared null value when absent.
    const Json& get(const std::string& key) const;
    bool has(const std::string& key) const;
    Json& set(const std::string& key, Json v);
    bool erase(const std::string& key);
    const std::vector<std::pair<std::string, Json>>& items() const { return obj_; }

    // Array access.
    size_t size() const { return type_ == Array ? arr_.size() : (type_ == Object ? obj_.size() : 0); }
    const Json& at(size_t i) const;
    void push(Json v) { if (type_ == Null) type_ = Array; arr_.push_back(std::move(v)); }

    std::string dump(int indent = -1) const;

private:
    void dumpTo(std::string& out, int indent, int depth) const;

    Type type_ = Null;
    bool b_ = false;
    double n_ = 0.0;
    std::string s_;
    std::vector<Json> arr_;
    std::vector<std::pair<std::string, Json>> obj_;  // insertion ordered
};

std::string jsonEscape(const std::string& s);  // returns a quoted JSON string literal

}  // namespace sfhud
