#ifndef BAAS_CPP_FEATURE_BAASFEATURE_H_
#define BAAS_CPP_FEATURE_BAASFEATURE_H_

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "BAASExceptions.h"
#include "feature/BaseFeature.h"

BAAS_NAMESPACE_BEGIN

class BAASFeature {
public:
    static void show();

    static void load();

    static void clear() noexcept;

    static const BaseFeature& get_feature(const std::string& feature_name);

    static std::vector<std::string> get_feature_list();

    [[nodiscard]] static inline bool contains(const std::string& feature_name) noexcept
    {
        return features.find(feature_name) != features.end();
    }

private:
    static void validate_references();

    static int load_from_json(const std::filesystem::path& json_path);

    static std::map<std::string, std::unique_ptr<BaseFeature>> features;
};

class BAASFeatureError : public BAASException {
public:
    explicit BAASFeatureError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_FEATURE_BAASFEATURE_H_
