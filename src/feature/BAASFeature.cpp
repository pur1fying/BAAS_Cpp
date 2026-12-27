#include "feature/BAASFeature.h"

#include <algorithm>
#include <cassert>
#include <functional>

#include "BAASGlobals.h"
#include "feature/FilterRGBMatchTemplateFeature.h"
#include "feature/JudgePointRGBRangeFeature.h"
#include "feature/MatchTemplateFeature.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("feature");

} // namespace

std::map<std::string, std::unique_ptr<BaseFeature>> BAASFeature::features;

void BAASFeature::clear() noexcept
{
    features.clear();
}

void BAASFeature::load()
{
    features.clear();
    if (!std::filesystem::exists(BAAS_FEATURE_DIR)) {
        BAAS_LOG_ERROR(kLog, "feature.dir_missing", "path", BAAS_FEATURE_DIR);
        return;
    }

    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(BAAS_FEATURE_DIR)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json(entry.path());
        }
    }
    validate_references();
    BAAS_LOG_INFO(kLog, "feature.loaded", "count", total_loaded);
}

int BAASFeature::load_from_json(const std::filesystem::path& path)
{
    BAASConfig feature_file(path, false);
    const nlohmann::json& j = feature_file.get_config();
    assert(j.is_object());
    int loaded = 0;
    for (const auto& item : j.items()) {
        auto temp = std::make_unique<BAASConfig>(item.value());
        if (features.find(item.key()) != features.end()) {
            BAAS_LOG_ERROR(kLog, "feature.duplicate", "name", item.key(), "path", path);
            continue;
        }
        int tp = temp->getInt("feature_type", -1);
        std::unique_ptr<BaseFeature> feature;
        switch (tp) {
            case -1:
                feature = std::make_unique<BaseFeature>(std::move(temp));
                break;
            case BAAS_MATCH_TEMPLATE_FEATURE:
                feature = std::make_unique<MatchTemplateFeature>(std::move(temp));
                break;
            case BAAS_FILTER_RGB_MATCH_TEMPLATE_FEATURE:
                feature = std::make_unique<FilterRGBMatchTemplateFeature>(std::move(temp));
                break;
            case BAAS_JUDGE_POINT_RGB_RANGE_FEATURE:
                feature = std::make_unique<JudgePointRGBRangeFeature>(std::move(temp));
                break;
            default:
                BAAS_LOG_ERROR(kLog, "feature.unknown_type", "name", item.key(), "type", tp);
                break;
        }
        if (feature) {
            feature->set_path(path.string());
            feature->set_name(item.key());
            features.emplace(item.key(), std::move(feature));
            ++loaded;
        }
    }
    return loaded;
}

void BAASFeature::show()
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    BAAS_LOG_DEBUG(kLog, "feature.list_start", "count", features.size());
    for (const auto& [name, feature] : features) {
        BAAS_LOG_DEBUG(kLog, "feature.entry", "name", name);
        feature->show();
    }
}

const BaseFeature& BAASFeature::get_feature(const std::string& feature_name)
{
    const auto it = features.find(feature_name);
    if (it == features.end()) {
        throw BAASFeatureError("Feature [ " + feature_name + " ] not found");
    }
    return *it->second;
}

std::vector<std::string> BAASFeature::get_feature_list()
{
    std::vector<std::string> feature_list;
    feature_list.reserve(features.size());
    for (const auto& [name, _] : features) {
        feature_list.push_back(name);
    }
    return feature_list;
}

void BAASFeature::validate_references()
{
    for (const auto& [name, feature] : features) {
        for (auto references : {std::ref(feature->and_features), std::ref(feature->or_features)}) {
            std::erase_if(references.get(), [&](const std::string& reference) {
                if (contains(reference)) {
                    return false;
                }
                BAAS_LOG_ERROR(kLog, "feature.missing_reference", "feature", name, "reference", reference);
                return true;
            });
        }
    }
}

BAAS_NAMESPACE_END
