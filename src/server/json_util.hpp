#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace cls {

// Lightweight zero-dependency C++20 JSON DOM (fully portable across Windows/macOS/Linux).
struct JsonValue {
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

    Type type = Type::kNull;
    bool bool_val = false;
    double num_val = 0.0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::map<std::string, JsonValue> obj_val;

    static JsonValue make_null() { return JsonValue{}; }
    static JsonValue make_bool(bool b) {
        JsonValue v;
        v.type = Type::kBool;
        v.bool_val = b;
        return v;
    }
    static JsonValue make_number(double n) {
        JsonValue v;
        v.type = Type::kNumber;
        v.num_val = n;
        return v;
    }
    static JsonValue make_string(std::string s) {
        JsonValue v;
        v.type = Type::kString;
        v.str_val = std::move(s);
        return v;
    }
    static JsonValue make_array() {
        JsonValue v;
        v.type = Type::kArray;
        return v;
    }
    static JsonValue make_object() {
        JsonValue v;
        v.type = Type::kObject;
        return v;
    }

    bool is_object() const { return type == Type::kObject; }
    bool is_array() const { return type == Type::kArray; }

    const JsonValue* find(const std::string& key) const {
        if (type != Type::kObject) return nullptr;
        auto it = obj_val.find(key);
        return it == obj_val.end() ? nullptr : &it->second;
    }

    std::string get_string(const std::string& key, const std::string& def = "") const {
        const auto* v = find(key);
        return (v && v->type == Type::kString) ? v->str_val : def;
    }
    double get_number(const std::string& key, double def = 0.0) const {
        const auto* v = find(key);
        return (v && v->type == Type::kNumber) ? v->num_val : def;
    }
    int get_int(const std::string& key, int def = 0) const {
        return int(get_number(key, double(def)));
    }
    bool get_bool(const std::string& key, bool def = false) const {
        const auto* v = find(key);
        return (v && v->type == Type::kBool) ? v->bool_val : def;
    }

    JsonValue& operator[](const std::string& key) {
        if (type != Type::kObject) type = Type::kObject;
        return obj_val[key];
    }
    void push_back(JsonValue val) {
        if (type != Type::kArray) type = Type::kArray;
        arr_val.push_back(std::move(val));
    }
};

std::string json_stringify(const JsonValue& v, bool pretty = true);
bool json_parse(const std::string& text, JsonValue& out);

}  // namespace cls
