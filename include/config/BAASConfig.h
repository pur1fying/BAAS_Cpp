#ifndef BAAS_CPP_CONFIG_BAASCONFIG_H_
#define BAAS_CPP_CONFIG_BAASCONFIG_H_

#define CONFIG_TYPE_STATIC_CONFIG 0
#define CONFIG_TYPE_DEFAULT_CONFIG 1
#define CONFIG_TYPE_CONFIG_NAME_CHANGE 2

#include <array>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <string>
#include <typeinfo>

#include "BAASExceptions.h"
#include "BAASTypes.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

class BAASConfig {
public:
    BAASConfig() = default;

    explicit BAASConfig(const nlohmann::json& j);

    BAASConfig(
            const std::filesystem::path& path,
            bool create
    );

    explicit BAASConfig(int config_type);

    explicit BAASConfig(const std::string& path);

    explicit BAASConfig(const std::filesystem::path& path);

    virtual ~BAASConfig() = default;

    void save();

    [[nodiscard]] inline unsigned int get_array_size(const std::string& key) const
    {
        assert(!key.empty());
        if (key[0] != '/') {
            auto it = config.find(key);
            if (it == config.end()) {
                throw_key_error("Key [ " + key + " ] not found.");
            }
            if (!it->is_array()) {
                throw_key_error("Value of [ " + key + " ] is not an array.");
            }
            return static_cast<unsigned int>(it->size());
        }
        const nlohmann::json* target = nullptr;
        try {
            target = &config.at(nlohmann::json::json_pointer(key));
        } catch (const std::exception&) {
            throw_key_error("Key [ " + key + " ] not found.");
        }
        if (!target->is_array()) {
            throw_key_error("Value of [ " + key + " ] is not an array.");
        }
        return static_cast<unsigned int>(target->size());
    }

    [[nodiscard]] inline nlohmann::json::value_t value_type(const std::string& key) const
    {
        assert(!key.empty());
        if (key[0] != '/') {
            auto it = config.find(key);
            if (it == config.end()) {
                throw_key_error("Key [ " + key + " ] not found.");
            }
            return it->type();
        }
        try {
            return config.at(nlohmann::json::json_pointer(key)).type();
        } catch (const std::exception&) {
            throw_key_error("Key [ " + key + " ] not found.");
        }
    }

    [[nodiscard]] inline bool contains(const std::string& key) const
    {
        assert(!key.empty());
        if (key[0] != '/') {
            return config.contains(key);
        }
        try {
            (void)config.at(nlohmann::json::json_pointer(key));
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    [[nodiscard]] inline int getInt(
            const std::string& key,
            int default_value = 0
    ) const
    {
        return get<int>(key, default_value);
    }

    [[nodiscard]] inline unsigned int getUInt(
            const std::string& key,
            unsigned int default_value = 0
    ) const
    {
        return get<unsigned int>(key, default_value);
    }

    [[nodiscard]] inline std::uint8_t getUInt8(
            const std::string& key,
            std::uint8_t default_value = 0
    ) const
    {
        return get<std::uint8_t>(key, default_value);
    }

    [[nodiscard]] inline std::array<std::uint8_t, 3> getVec3b(
            const std::string& key,
            const std::array<std::uint8_t, 3>& default_value = {0, 0, 0}
    ) const
    {
        return get<std::array<std::uint8_t, 3>>(key, default_value);
    }

    [[nodiscard]] inline nlohmann::json getJson(
            const std::string& key,
            const nlohmann::json& default_value = nlohmann::json()
    ) const
    {
        return get<nlohmann::json>(key, default_value);
    }

    [[nodiscard]] inline float getFloat(
            const std::string& key,
            float default_value = 0.0f
    ) const
    {
        return get<float>(key, default_value);
    }

    [[nodiscard]] inline double getDouble(
            const std::string& key,
            double default_value = 0.0
    ) const
    {
        return get<double>(key, default_value);
    }

    [[nodiscard]] inline std::string getString(
            const std::string& key,
            const std::string& default_value = ""
    ) const
    {
        return get<std::string>(key, default_value);
    }

    [[nodiscard]] inline std::filesystem::path getPath(
            const std::string& key,
            const std::filesystem::path& default_value = ""
    ) const
    {
        const std::string str_path = getString(key, BAASTextUtil::path_to_utf8(default_value));
        if (str_path.empty()) {
            return {};
        }
        return BAASTextUtil::utf8_to_path(str_path);
    }

    [[nodiscard]] inline bool getBool(
            const std::string& key,
            bool default_value = false
    ) const
    {
        return get<bool>(key, default_value);
    }

    template <typename T>
    [[nodiscard]] inline T get(
            const std::string& key,
            const T& default_value
    ) const noexcept
    {
        assert(!key.empty());
        if (key[0] != '/') {
            auto it = config.find(key);
            if (it == config.end()) {
                return default_value;
            }
            try {
                return it->get<T>();
            } catch (const std::exception&) {
                return default_value;
            }
        }
        try {
            return config.at(nlohmann::json::json_pointer(key)).get<T>();
        } catch (const std::exception&) {
            return default_value;
        }
    }

    template <typename T>
    [[nodiscard]] inline T get(const std::string& key) const
    {
        T default_value{};
        assert(!key.empty());
        if (key[0] != '/') {
            auto it = config.find(key);
            if (it == config.end()) {
                throw_key_error("Key [ " + key + " ] not found.");
            }
            try {
                return it->get<T>();
            } catch (const std::exception&) {
                throw_type_error(
                        "Value With Key [ " + key + " ] Type Error. Real : " +
                        std::string(it->type_name()) + " .Expected : " + typeid(default_value).name()
                );
            }
        }
        try {
            return config.at(nlohmann::json::json_pointer(key)).get<T>();
        } catch (const nlohmann::json::out_of_range& e) {
            throw_key_error("Key [ " + key + " ] not found." + std::string(e.what()));
        } catch (const nlohmann::json::parse_error& e) {
            throw_key_error("Key [ " + key + " ] invalid pointer." + std::string(e.what()));
        } catch (const nlohmann::json::type_error&) {
            throw_type_error(
                    "Value With Key [ " + key + " ] Type Error. Real : " +
                    std::string(config.type_name()) + " .Expected : " + typeid(default_value).name()
            );
        }
    }

    template <typename T>
    void replace(
            const std::string& key,
            const T& value
    )
    {
        assert(!key.empty());
        if (key[0] != '/') {
            auto it = findByKey(key);
            if (*it != value) {
                *it = value;
            }
            return;
        }
        try {
            nlohmann::json& j = config.at(nlohmann::json::json_pointer(key));
            if (j != value) {
                j = value;
            }
        } catch (const std::exception& e) {
            throw_key_error("Key [ " + key + " ] not found : " + std::string(e.what()));
        }
    }

    void remove(const std::string& key);

    static nlohmann::json flatten_json(const nlohmann::json& value);

    static nlohmann::json unflatten_json(const nlohmann::json& flat);

    [[nodiscard]] inline const std::filesystem::path& get_path() const noexcept
    {
        return path;
    }

    [[nodiscard]] inline const nlohmann::json& get_config() const noexcept
    {
        return config;
    }

protected:
    void _check_p(const std::filesystem::path& rel_path);

    void _init_config();

    inline nlohmann::json::iterator findByKey(const std::string& key)
    {
        nlohmann::json::iterator it = config.find(key);
        if (it == config.end()) {
            throw_key_error("Key [ " + key + " ] not found.");
        }
        return it;
    }

    [[noreturn]] inline void throw_key_error(const std::string& desc) const
    {
        std::string msg;
        if (!path.empty()) {
            msg = "In Config file : [ " + BAASTextUtil::path_to_utf8(path) + " ] : \n";
        }
        msg += desc;
        throw KeyError(msg);
    }

    [[noreturn]] inline void throw_type_error(const std::string& desc) const
    {
        std::string msg;
        if (!path.empty()) {
            msg = "In Config file : [ " + BAASTextUtil::path_to_utf8(path) + " ] : \n";
        }
        msg += desc;
        throw TypeError(msg);
    }

    nlohmann::json config = nlohmann::json::object();
    std::filesystem::path path;
};

extern const BAASConfig* config_name_change;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CONFIG_BAASCONFIG_H_
