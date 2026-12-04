#pragma once
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <nlohmann/json.hpp>
#include "BAASLogger.h"
BAAS_NAMESPACE_BEGIN
class BAASConfig {
public:
    BAASConfig() : logger(BAASGlobalLogger), config(nlohmann::json::object()) {}
    explicit BAASConfig(const nlohmann::json& value, BAASLogger* value_logger = nullptr)
        : logger(value_logger == nullptr ? BAASGlobalLogger : value_logger), config(value) {}
    [[nodiscard]] const nlohmann::json& get_config() const { return config; }
    [[nodiscard]] nlohmann::json::const_iterator find(const std::string& key) const { return config.find(key); }
    [[nodiscard]] nlohmann::json::const_iterator end() const { return config.end(); }
    void getBAASConfig(const std::string& key, BAASConfig& output, BAASLogger* value_logger = nullptr) const {
        const auto* value = locate(key);
        if (value == nullptr) throw ValueError("Key not found: " + key);
        output = BAASConfig(*value, value_logger == nullptr ? logger : value_logger);
    }
    [[nodiscard]] int getInt(const std::string& key, int fallback = 0) const { return get<int>(key, fallback); }
    [[nodiscard]] long long getLLong(const std::string& key, long long fallback = 0) const { return get<long long>(key, fallback); }
    [[nodiscard]] double getDouble(const std::string& key, double fallback = 0.0) const { return get<double>(key, fallback); }
    [[nodiscard]] std::string getString(const std::string& key, std::string fallback = {}) const { return get<std::string>(key, std::move(fallback)); }
    template <class T> void insert(const std::string& key, T&& value) {
        if (!key.empty() && key.front() == '/') config[nlohmann::json::json_pointer(key)] = std::forward<T>(value);
        else config[key] = std::forward<T>(value);
    }
    template <class T> void update(const std::string& key, T&& value) { insert(key, std::forward<T>(value)); }
private:
    template <class T> [[nodiscard]] T get(const std::string& key, T fallback) const {
        const auto* value = locate(key);
        if (value == nullptr) return fallback;
        try { return value->get<T>(); } catch (const std::exception&) { return fallback; }
    }
    [[nodiscard]] const nlohmann::json* locate(const std::string& key) const {
        try {
            if (!key.empty() && key.front() == '/') return &config.at(nlohmann::json::json_pointer(key));
            const auto found = config.find(key);
            return found == config.end() ? nullptr : &*found;
        } catch (const std::exception&) { return nullptr; }
    }
    BAASLogger* logger;
    nlohmann::json config;
};
class BAAS {
public:
    explicit BAAS(BAASLogger* value_logger) : logger_(value_logger) {}
    [[nodiscard]] BAASLogger* get_logger() const { return logger_; }
    template <class... Args> void solve_procedure(Args&&...) {}
    void i_update_screenshot_array() {}
private:
    BAASLogger* logger_;
};
BAAS_NAMESPACE_END
