#ifndef BAAS_CPP_CONFIG_BAASCONFIG_H_
#define BAAS_CPP_CONFIG_BAASCONFIG_H_

#define CONFIG_TYPE_STATIC_CONFIG 0
#define CONFIG_TYPE_DEFAULT_CONFIG 1
#define CONFIG_TYPE_CONFIG_NAME_CHANGE 2
#define CONFIG_TYPE_DEFAULT_GLOBAL_SETTING 3

#include <array>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <typeinfo>

#include "BAASExceptions.h"
#include "BAASLogger.h"
#include "BAASTypes.h"

BAAS_NAMESPACE_BEGIN

class BAASConfig {
public:
    BAASConfig() = default;

    explicit BAASConfig(
            const nlohmann::json& j,
            BAASLogger* logger = BAASGlobalLogger
    );

    explicit BAASConfig(
            const std::filesystem::path& path,
            BAASLogger* logger,
            bool create = false
    );

    explicit BAASConfig(int config_type);

    explicit BAASConfig(const std::string& path);

    explicit BAASConfig(const std::filesystem::path& path);

    virtual ~BAASConfig() = default;

    void save();

    [[nodiscard]] nlohmann::json::const_iterator begin() const
    {
        return config.begin();
    }

    [[nodiscard]] nlohmann::json::const_iterator end() const
    {
        return config.end();
    }

    [[nodiscard]] nlohmann::json::const_iterator find(const std::string& key) const
    {
        return config.find(key);
    }

    inline unsigned int get_array_size(const std::string& key) const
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

    inline nlohmann::json::value_t value_type(const std::string& key) const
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

    inline void getBAASConfig(
            const std::string& key,
            BAASConfig& output,
            BAASLogger* out_logger = BAASGlobalLogger
    ) const
    {
        assert(!key.empty());
        if (key[0] != '/') {
            auto it = config.find(key);
            if (it == config.end()) {
                throw_key_error("Key [ " + key + " ] not found.");
            }
            output = BAASConfig(*it, out_logger);
            return;
        }
        try {
            output = BAASConfig(config.at(nlohmann::json::json_pointer(key)), out_logger);
        } catch (const std::exception&) {
            throw_key_error("Key [ " + key + " ] not found.");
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

    [[nodiscard]] inline BAASPoint get_point(
            const std::string& key,
            const BAASPoint& default_value = {0, 0}
    ) const
    {
        return get<BAASPoint>(key, default_value);
    }

    [[nodiscard]] inline BAASRectangle get_rect(
            const std::string& key,
            const BAASRectangle& default_value = {0, 0, 0, 0}
    ) const
    {
        return get<BAASRectangle>(key, default_value);
    }

    [[nodiscard]] inline long getLong(
            const std::string& key,
            long default_value = 0
    ) const
    {
        return get<long>(key, default_value);
    }

    [[nodiscard]] inline unsigned long getULong(
            const std::string& key,
            unsigned long default_value = 0
    ) const
    {
        return get<unsigned long>(key, default_value);
    }

    [[nodiscard]] inline long long getLLong(
            const std::string& key,
            long long default_value = 0
    ) const
    {
        return get<long long>(key, default_value);
    }

    [[nodiscard]] inline unsigned long long getULLong(
            const std::string& key,
            unsigned long long default_value = 0
    ) const
    {
        return get<unsigned long long>(key, default_value);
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
        std::string str_path = getString(key, default_value.string());
#ifdef _WIN32
        const std::size_t size = str_path.size();
        if (size == 0) {
            return {};
        }
        std::wstring wstr_path;
        const std::size_t expected_utf16_words = simdutf::utf16_length_from_utf8(str_path.c_str(), size);
        wstr_path.resize(expected_utf16_words);
        (void)simdutf::convert_utf8_to_utf16le(
                str_path.c_str(),
                size,
                reinterpret_cast<char16_t*>(wstr_path.data())
        );
        return std::filesystem::path(wstr_path);
#else
        return std::filesystem::path(str_path);
#endif
    }

    [[nodiscard]] inline bool getBool(
            const std::string& key,
            bool default_value = false
    ) const
    {
        return get<bool>(key, default_value);
    }

    template <typename T>
    inline T get(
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
    inline T get(const std::string& key) const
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

    template <typename T>
    inline void replace_and_save(
            const std::string& key,
            const T& value
    )
    {
        replace(key, value);
        save();
    }

    template <typename T>
    void update(
            const std::string& key,
            const T& value
    )
    {
        assert(!key.empty());
        if (key[0] != '/') {
            auto it = config.find(key);
            if (it == config.end()) {
                if (logger != nullptr) {
                    std::string log = "create key [ " + key + " ]";
                    if (!path.empty()) {
                        log += " in config file : [ " + path.string() + " ]";
                    }
                    logger->BAASInfo(log);
                }
                config[key] = value;
            } else if (*it != value) {
                *it = value;
            }
            return;
        }
        try {
            nlohmann::json& j = config.at(nlohmann::json::json_pointer(key));
            if (j != value) {
                j = value;
            }
        } catch (const std::exception&) {
            config[nlohmann::json::json_pointer(key)] = value;
        }
    }

    template <typename T>
    inline void update_reference(
            const std::string& key,
            const T& value
    )
    {
        update(key, value);
    }

    void update(const BAASConfig* patch)
    {
        if (patch == nullptr) {
            return;
        }
        for (const auto& item : patch->get_config().items()) {
            update(item.key(), item.value());
        }
    }

    template <typename T>
    inline void update_and_save(
            const std::string& key,
            const T& value
    )
    {
        update(key, value);
        save();
    }

    template <typename T>
    inline void insert(
            const std::string& key,
            const T& value
    )
    {
        assert(!key.empty());
        config[key] = value;
    }

    void remove(const std::string& key);

    inline void remove_and_save(const std::string& key)
    {
        remove(key);
        save();
    }

    static nlohmann::json flatten_json(const nlohmann::json& value);

    static nlohmann::json unflatten_json(const nlohmann::json& flat);

    void my_flatten();

    void my_unflatten();

    void show(
            int indent = 4,
            bool ensure_ascii = false
    ) const;

    void diff(
            const nlohmann::json& j,
            nlohmann::json& result
    ) const;

    void clear() noexcept;

    void replace_all(const nlohmann::json& new_config);

    static inline void parent_pointer(std::string& ptr)
    {
        if (!ptr.empty()) {
            ptr = ptr.substr(0, ptr.find_last_of('/'));
        }
    }

    [[nodiscard]] inline const std::string& get_config_name() const
    {
        return config_name;
    }

    [[nodiscard]] inline BAASLogger* get_logger() const
    {
        return logger;
    }

    [[nodiscard]] inline const std::filesystem::path& get_path() const
    {
        return path;
    }

    [[nodiscard]] inline const nlohmann::json& get_config() const
    {
        return config;
    }

protected:
    void _check_p(const std::filesystem::path& rel_path);

    void _get_logger();

    void _init_config();

    inline nlohmann::json::iterator findByKey(const std::string& key)
    {
        nlohmann::json::iterator it = config.find(key);
        if (it == config.end()) {
            throw_key_error("Key [ " + key + " ] not found.");
        }
        return it;
    }

    template <typename T>
    inline void updateByKey(
            const std::string& key,
            const T& value
    )
    {
        if (!config.contains(key) || config[key] != value) {
            config[key] = value;
        }
    }

    inline void removeByKey(const std::string& key)
    {
        if (config.contains(key)) {
            config.erase(key);
        }
    }

    [[noreturn]] inline void throw_key_error(const std::string& desc) const
    {
        std::string msg;
        if (!path.empty()) {
            msg = "In Config file : [ " + path.string() + " ] : \n";
        }
        msg += desc;
        throw KeyError(msg);
    }

    [[noreturn]] inline void throw_type_error(const std::string& desc) const
    {
        std::string msg;
        if (!path.empty()) {
            msg = "In Config file : [ " + path.string() + " ] : \n";
        }
        msg += desc;
        throw TypeError(msg);
    }

    BAASLogger* logger = nullptr;
    nlohmann::json config = nlohmann::json::object();
    std::filesystem::path path;
    std::string config_name;
    std::string config_type;
};

extern const BAASConfig* config_name_change;
extern std::unique_ptr<const BAASConfig> default_global_setting;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CONFIG_BAASCONFIG_H_
