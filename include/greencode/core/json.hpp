#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace greencode {

class Json {
public:
    enum class Type : uint8_t {
        Null,
        Bool,
        Int,
        Double,
        String,
        Array,
        Object,
    };

    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json, std::less<>>;

    Json() noexcept : data_(std::monostate{}) {}
    Json(std::nullptr_t) noexcept : data_(std::monostate{}) {}
    Json(bool b) noexcept : data_(b) {}
    Json(int i) noexcept : data_(static_cast<int64_t>(i)) {}
    Json(int64_t i) noexcept : data_(i) {}
    Json(uint64_t u) noexcept : data_(static_cast<int64_t>(u)) {}
    Json(double d) noexcept : data_(d) {}
    Json(const char* s) : data_(std::string(s ? s : "")) {}
    Json(std::string s) : data_(std::move(s)) {}
    Json(std::string_view s) : data_(std::string(s)) {}
    Json(Array a) : data_(std::move(a)) {}
    Json(Object o) : data_(std::move(o)) {}

    static Json array() { return Json(Array{}); }
    static Json object() { return Json(Object{}); }

    Type type() const noexcept {
        return static_cast<Type>(data_.index());
    }

    bool is_null() const noexcept { return std::holds_alternative<std::monostate>(data_); }
    bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }
    bool is_int() const noexcept { return std::holds_alternative<int64_t>(data_); }
    bool is_double() const noexcept { return std::holds_alternative<double>(data_); }
    bool is_number() const noexcept { return is_int() || is_double(); }
    bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }
    bool is_array() const noexcept { return std::holds_alternative<Array>(data_); }
    bool is_object() const noexcept { return std::holds_alternative<Object>(data_); }

    bool as_bool(bool fallback = false) const noexcept {
        if (auto p = std::get_if<bool>(&data_)) return *p;
        return fallback;
    }

    int64_t as_int(int64_t fallback = 0) const noexcept {
        if (auto p = std::get_if<int64_t>(&data_)) return *p;
        if (auto p = std::get_if<double>(&data_)) return static_cast<int64_t>(*p);
        return fallback;
    }

    uint64_t as_uint(uint64_t fallback = 0) const noexcept {
        if (auto p = std::get_if<int64_t>(&data_)) return *p >= 0 ? static_cast<uint64_t>(*p) : fallback;
        if (auto p = std::get_if<double>(&data_)) return *p >= 0 ? static_cast<uint64_t>(*p) : fallback;
        return fallback;
    }

    double as_double(double fallback = 0.0) const noexcept {
        if (auto p = std::get_if<double>(&data_)) return *p;
        if (auto p = std::get_if<int64_t>(&data_)) return static_cast<double>(*p);
        return fallback;
    }

    const std::string& as_string() const noexcept {
        static const std::string empty;
        if (auto p = std::get_if<std::string>(&data_)) return *p;
        return empty;
    }

    std::string as_string_or(std::string_view fallback) const {
        if (auto p = std::get_if<std::string>(&data_)) return *p;
        return std::string(fallback);
    }

    const Array& as_array() const noexcept {
        static const Array empty;
        if (auto p = std::get_if<Array>(&data_)) return *p;
        return empty;
    }

    Array& as_array_mut() {
        if (!is_array()) data_ = Array{};
        return std::get<Array>(data_);
    }

    const Object& as_object() const noexcept {
        static const Object empty;
        if (auto p = std::get_if<Object>(&data_)) return *p;
        return empty;
    }

    Object& as_object_mut() {
        if (!is_object()) data_ = Object{};
        return std::get<Object>(data_);
    }

    bool contains(std::string_view key) const noexcept {
        if (auto p = std::get_if<Object>(&data_)) {
            return p->find(key) != p->end();
        }
        return false;
    }

    const Json& operator[](std::string_view key) const noexcept {
        static const Json null_json;
        if (auto p = std::get_if<Object>(&data_)) {
            auto it = p->find(key);
            if (it != p->end()) return it->second;
        }
        return null_json;
    }

    Json& operator[](const std::string& key) {
        return as_object_mut()[key];
    }

    const Json& at(size_t idx) const noexcept {
        static const Json null_json;
        if (auto p = std::get_if<Array>(&data_)) {
            if (idx < p->size()) return (*p)[idx];
        }
        return null_json;
    }

    void push_back(Json v) { as_array_mut().push_back(std::move(v)); }

    size_t size() const noexcept {
        if (auto p = std::get_if<Array>(&data_)) return p->size();
        if (auto p = std::get_if<Object>(&data_)) return p->size();
        if (auto p = std::get_if<std::string>(&data_)) return p->size();
        return 0;
    }

    bool empty() const noexcept { return size() == 0; }

    std::string get_str(std::string_view key, std::string_view fallback = "") const {
        const Json& v = (*this)[key];
        return v.is_string() ? v.as_string() : std::string(fallback);
    }

    int64_t get_int(std::string_view key, int64_t fallback = 0) const noexcept {
        const Json& v = (*this)[key];
        return v.is_number() ? v.as_int(fallback) : fallback;
    }

    bool get_bool(std::string_view key, bool fallback = false) const noexcept {
        const Json& v = (*this)[key];
        return v.is_bool() ? v.as_bool(fallback) : fallback;
    }

    std::string dump(int indent = -1) const;
    static std::optional<Json> parse(std::string_view input, std::string* error_out = nullptr);

    bool operator==(const Json& other) const noexcept = default;

private:
    std::variant<std::monostate, bool, int64_t, double, std::string, Array, Object> data_;
};

}  // namespace greencode
