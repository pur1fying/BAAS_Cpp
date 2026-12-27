#include "feature/BAASFeature.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>

#include "BAASGlobals.h"
#include "feature/FilterRGBMatchTemplateFeature.h"
#include "feature/JudgePointRGBRangeFeature.h"
#include "feature/MatchTemplateFeature.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("feature");

} // namespace

std::shared_ptr<const BAASFeature::FeatureMap> BAASFeature::features_ =
        std::make_shared<const BAASFeature::FeatureMap>();
std::shared_mutex BAASFeature::features_mutex_;
std::atomic<std::uint64_t> BAASFeature::registry_generation_{0};

void BAASFeature::clear() noexcept
{
    std::shared_ptr<const FeatureMap> old_features;
    try {
        auto empty = std::make_shared<const FeatureMap>();
        {
            std::unique_lock<std::shared_mutex> lock(features_mutex_);
            old_features = std::move(features_);
            features_ = std::move(empty);
            registry_generation_.fetch_add(1, std::memory_order_release);
        }
    } catch (...) {
        std::unique_lock<std::shared_mutex> lock(features_mutex_);
        old_features = std::move(features_);
        features_.reset();
        registry_generation_.fetch_add(1, std::memory_order_release);
    }
}

std::uint64_t BAASFeature::generation() noexcept
{
    return registry_generation_.load(std::memory_order_acquire);
}

std::shared_ptr<const BAASFeature::FeatureMap> BAASFeature::snapshot() noexcept
{
    std::shared_lock<std::shared_mutex> lock(features_mutex_);
    return features_;
}

void BAASFeature::load()
{
    if (!std::filesystem::exists(BAAS_FEATURE_DIR)) {
        clear();
        BAAS_LOG_ERROR(kLog, "feature.dir_missing", "path", BAAS_FEATURE_DIR);
        return;
    }

    StagedFeatureMap staged;
    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(BAAS_FEATURE_DIR)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json(entry.path(), staged);
        }
    }
    validate_references(staged);
    validate_acyclic(staged);

    auto committed = std::make_shared<FeatureMap>();
    for (auto& [name, feature] : staged) {
        committed->emplace(name, std::move(feature));
    }

    std::shared_ptr<const FeatureMap> old_features;
    {
        std::unique_lock<std::shared_mutex> lock(features_mutex_);
        old_features = std::move(features_);
        features_ = std::move(committed);
        registry_generation_.fetch_add(1, std::memory_order_release);
    }
    BAAS_LOG_INFO(kLog, "feature.loaded", "count", total_loaded);
}

int BAASFeature::load_from_json(
        const std::filesystem::path& path,
        StagedFeatureMap& staged
)
{
    BAASConfig feature_file(path, false);
    const nlohmann::json& j = feature_file.get_config();
    if (!j.is_object()) {
        throw ValueError(
                "Feature file must contain a JSON object: " + BAASTextUtil::path_to_utf8(path)
        );
    }
    int loaded = 0;
    for (const auto& item : j.items()) {
        auto temp = std::make_unique<BAASConfig>(item.value());
        if (staged.find(item.key()) != staged.end()) {
            BAAS_LOG_ERROR(kLog, "feature.duplicate", "name", item.key(), "path", path);
            continue;
        }
        int tp = temp->getInt("feature_type", -1);
        std::shared_ptr<BaseFeature> feature;
        switch (tp) {
            case -1:
                feature = std::make_shared<BaseFeature>(std::move(temp));
                break;
            case BAAS_MATCH_TEMPLATE_FEATURE:
                feature = std::make_shared<MatchTemplateFeature>(std::move(temp));
                break;
            case BAAS_FILTER_RGB_MATCH_TEMPLATE_FEATURE:
                feature = std::make_shared<FilterRGBMatchTemplateFeature>(std::move(temp));
                break;
            case BAAS_JUDGE_POINT_RGB_RANGE_FEATURE:
                feature = std::make_shared<JudgePointRGBRangeFeature>(std::move(temp));
                break;
            default:
                BAAS_LOG_ERROR(kLog, "feature.unknown_type", "name", item.key(), "type", tp);
                break;
        }
        if (feature) {
            feature->set_path(BAASTextUtil::path_to_utf8(path));
            feature->set_name(item.key());
            staged.emplace(item.key(), std::move(feature));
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
    const auto snap = snapshot();
    if (!snap) {
        return;
    }
    BAAS_LOG_DEBUG(kLog, "feature.list_start", "count", snap->size());
    for (const auto& [name, feature] : *snap) {
        BAAS_LOG_DEBUG(kLog, "feature.entry", "name", name);
        feature->show();
    }
}

std::shared_ptr<const BaseFeature> BAASFeature::find_feature(const std::string& feature_name)
{
    const auto snap = snapshot();
    if (!snap) {
        return nullptr;
    }
    const auto it = snap->find(feature_name);
    return it != snap->end() ? it->second : nullptr;
}

bool BAASFeature::contains(const std::string& feature_name)
{
    const auto snap = snapshot();
    return snap && snap->find(feature_name) != snap->end();
}

const BaseFeature& BAASFeature::get_feature(const std::string& feature_name)
{
    std::shared_lock<std::shared_mutex> lock(features_mutex_);
    if (!features_) {
        throw BAASFeatureError("Feature [ " + feature_name + " ] not found");
    }
    const auto it = features_->find(feature_name);
    if (it == features_->end() || !it->second) {
        throw BAASFeatureError("Feature [ " + feature_name + " ] not found");
    }
    return *it->second;
}

std::vector<std::string> BAASFeature::get_feature_list()
{
    const auto snap = snapshot();
    std::vector<std::string> feature_list;
    if (!snap) {
        return feature_list;
    }
    feature_list.reserve(snap->size());
    for (const auto& [name, _] : *snap) {
        feature_list.push_back(name);
    }
    return feature_list;
}

void BAASFeature::validate_references(StagedFeatureMap& staged)
{
    for (const auto& [name, feature] : staged) {
        for (auto references : {std::ref(feature->and_features), std::ref(feature->or_features)}) {
            std::erase_if(references.get(), [&](const std::string& reference) {
                if (staged.find(reference) != staged.end()) {
                    return false;
                }
                BAAS_LOG_ERROR(kLog, "feature.missing_reference", "feature", name, "reference", reference);
                return true;
            });
        }
    }
}

void BAASFeature::validate_acyclic(const StagedFeatureMap& staged)
{
    enum class VisitState : std::uint8_t {
        UNVISITED = 0,
        VISITING = 1,
        VISITED = 2
    };

    struct Frame {
        const std::string* name;
        std::size_t edge_idx;
    };

    std::map<std::string, VisitState> visit_state;
    std::vector<std::string> active_path;

    for (const auto& [root_name, _] : staged) {
        if (visit_state[root_name] != VisitState::UNVISITED) {
            continue;
        }

        std::vector<Frame> stack;
        stack.push_back(Frame{&root_name, 0});
        visit_state[root_name] = VisitState::VISITING;
        active_path.push_back(root_name);

        while (!stack.empty()) {
            Frame& top = stack.back();
            const BaseFeature& feat = *staged.at(*top.name);
            const auto& and_refs = feat.get_and_features();
            const auto& or_refs = feat.get_or_features();
            const std::size_t total_edges = and_refs.size() + or_refs.size();

            if (top.edge_idx >= total_edges) {
                visit_state[*top.name] = VisitState::VISITED;
                active_path.pop_back();
                stack.pop_back();
                continue;
            }

            const std::string& next_name = (top.edge_idx < and_refs.size())
                    ? and_refs[top.edge_idx]
                    : or_refs[top.edge_idx - and_refs.size()];
            ++top.edge_idx;

            const auto next_it = staged.find(next_name);
            if (next_it == staged.end()) {
                continue;
            }

            const VisitState next_state = visit_state[next_name];
            if (next_state == VisitState::VISITING) {
                std::string cycle_desc;
                const auto cycle_start = std::find(active_path.begin(), active_path.end(), next_name);
                for (auto it = cycle_start; it != active_path.end(); ++it) {
                    if (!cycle_desc.empty()) {
                        cycle_desc += " -> ";
                    }
                    cycle_desc += *it;
                }
                cycle_desc += " -> " + next_name;
                BAAS_LOG_ERROR(kLog, "feature.cycle_detected", "cycle", cycle_desc);
                throw ValueError("Cyclic feature reference detected: " + cycle_desc);
            }

            if (next_state == VisitState::UNVISITED) {
                visit_state[next_name] = VisitState::VISITING;
                active_path.push_back(next_name);
                stack.push_back(Frame{&next_it->first, 0});
            }
        }
    }
}

BAAS_NAMESPACE_END
