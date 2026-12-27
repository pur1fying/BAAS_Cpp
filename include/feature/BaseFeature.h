#ifndef BAAS_CPP_FEATURE_BASEFEATURE_H_
#define BAAS_CPP_FEATURE_BASEFEATURE_H_

#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <opencv2/opencv.hpp>

#include "config/BAASConfig.h"
#include "feature/FeatureContext.h"

BAAS_NAMESPACE_BEGIN

class BaseFeature {
public:
    explicit BaseFeature(std::unique_ptr<BAASConfig> config);

    virtual ~BaseFeature() = default;

    [[nodiscard]] const std::vector<std::string>& get_and_features() const;

    [[nodiscard]] const std::vector<std::string>& get_or_features() const;

    [[nodiscard]] bool is_primitive() const;

    [[nodiscard]] bool has_and_feature() const;

    [[nodiscard]] bool has_or_feature() const;

    virtual void show() const;

    virtual bool appear(
            const FeatureContext& context,
            FeatureMatchResult& output
    ) const;

    virtual double self_average_cost(const FeatureContext& context) const;

    [[nodiscard]] double all_average_cost(const FeatureContext& context) const;

    [[nodiscard]] double all_average_cost(
            const FeatureContext& context,
            const std::map<std::string, std::shared_ptr<const BaseFeature>>& feature_map,
            std::unordered_map<const BaseFeature*, double>& memo
    ) const;

    [[nodiscard]] inline const BAASConfig& get_config() const
    {
        return *config;
    }

    inline void set_path(const std::string& feature_path)
    {
        this->path = feature_path;
    }

    inline void set_name(const std::string& feature_name)
    {
        this->name = feature_name;
    }

    [[nodiscard]] inline const std::string& get_name() const
    {
        return name;
    }

    [[nodiscard]] inline const std::string& get_path() const
    {
        return path;
    }

    [[nodiscard]] inline int get_feature_type() const
    {
        return feature_type;
    }

protected:
    void _display_basic_info() const;

    std::vector<std::string> and_features;

    std::vector<std::string> or_features;

    std::unique_ptr<BAASConfig> config;

    std::string path;

    std::string name;

    friend class BAASFeature;

    int feature_type = -1;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_FEATURE_BASEFEATURE_H_
