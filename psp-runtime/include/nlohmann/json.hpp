#pragma once

#include <string>
#include <unordered_map>

namespace nlohmann {
class json {
public:
    json() = default;
    template <typename T> json(const T&) {}
    template <typename T> T value(const std::string&, const T& def) const { return def; }
    bool contains(const std::string&) const { return false; }
    bool is_object() const { return true; }
    bool empty() const { return true; }
    json& operator[](const std::string&) { return *this; }
    const json& operator[](const std::string&) const { return *this; }
    template <typename T> json& operator=(const T&) { return *this; }
    template <typename T> operator T() const { return T{}; }
};
} // namespace nlohmann
