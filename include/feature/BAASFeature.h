#ifndef BAAS_CPP_FEATURE_BAASFEATURE_H_
#define BAAS_CPP_FEATURE_BAASFEATURE_H_

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <shared_mutex>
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

    [[nodiscard]] static bool contains(const std::string& feature_name);

    [[nodiscard]] static std::uint64_t generation() noexcept;

private:
    using FeatureMap = std::map<std::string, std::unique_ptr<BaseFeature>>;

    static void validate_references(FeatureMap& staged);

    static void validate_acyclic(const FeatureMap& staged);

    static int load_from_json(
            const std::filesystem::path& json_path,
            FeatureMap& staged
    );

    static FeatureMap features;
    static std::shared_mutex features_mutex_;
    static std::atomic<std::uint64_t> registry_generation_;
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
