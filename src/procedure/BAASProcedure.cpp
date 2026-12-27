#include "procedure/BAASProcedure.h"

#include <mutex>
#include <utility>

#include "BAASGlobals.h"
#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"
#include "procedure/AppearThenClickProcedure.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("procedure");

} // namespace

std::shared_ptr<const BAASProcedure::ProcedureMap> BAASProcedure::procedures_ =
        std::make_shared<const BAASProcedure::ProcedureMap>();
std::shared_mutex BAASProcedure::procedures_mutex_;

void BAASProcedure::clear() noexcept
{
    std::shared_ptr<const ProcedureMap> old_procedures;
    try {
        auto empty = std::make_shared<const ProcedureMap>();
        {
            std::unique_lock<std::shared_mutex> lock(procedures_mutex_);
            old_procedures = std::move(procedures_);
            procedures_ = std::move(empty);
        }
    } catch (...) {
        std::unique_lock<std::shared_mutex> lock(procedures_mutex_);
        old_procedures = std::move(procedures_);
        procedures_.reset();
    }
}

std::shared_ptr<const BAASProcedure::ProcedureMap> BAASProcedure::snapshot() noexcept
{
    std::shared_lock<std::shared_mutex> lock(procedures_mutex_);
    return procedures_;
}

void BAASProcedure::load()
{
    if (!std::filesystem::exists(BAAS_PROCEDURE_DIR)) {
        clear();
        BAAS_LOG_ERROR(kLog, "procedure.dir_missing", "path", BAAS_PROCEDURE_DIR);
        return;
    }

    auto staged = std::make_shared<ProcedureMap>();
    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(BAAS_PROCEDURE_DIR)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json(entry.path(), *staged);
        }
    }

    const auto missing = validate_feature_references_for_map(*staged, true);
    std::shared_ptr<const ProcedureMap> old_procedures;
    {
        std::unique_lock<std::shared_mutex> lock(procedures_mutex_);
        old_procedures = std::move(procedures_);
        procedures_ = std::move(staged);
    }
    BAAS_LOG_INFO(
            kLog,
            "procedure.loaded",
            "count",
            total_loaded,
            "missing_feature_refs",
            missing.size()
    );
}

std::shared_ptr<const BaseProcedure> BAASProcedure::find_procedure(const std::string& procedure_name)
{
    const auto snap = snapshot();
    if (!snap) {
        return nullptr;
    }
    const auto it = snap->find(procedure_name);
    return it != snap->end() ? it->second : nullptr;
}

bool BAASProcedure::contains(const std::string& procedure_name)
{
    const auto snap = snapshot();
    return snap && snap->find(procedure_name) != snap->end();
}

const BaseProcedure& BAASProcedure::get_procedure(const std::string& procedure_name)
{
    std::shared_lock<std::shared_mutex> lock(procedures_mutex_);
    if (!procedures_) {
        throw BAASProcedureError("Procedure [ " + procedure_name + " ] not found");
    }
    auto it = procedures_->find(procedure_name);
    if (it == procedures_->end() || !it->second) {
        throw BAASProcedureError("Procedure [ " + procedure_name + " ] not found");
    }
    return *it->second;
}

std::vector<std::string> BAASProcedure::get_procedure_list()
{
    const auto snap = snapshot();
    std::vector<std::string> names;
    if (!snap) {
        return names;
    }
    names.reserve(snap->size());
    for (const auto& [name, _] : *snap) {
        names.push_back(name);
    }
    return names;
}

std::vector<std::pair<std::string, std::string>> BAASProcedure::validate_feature_references()
{
    const auto snap = snapshot();
    if (!snap) {
        return {};
    }
    return validate_feature_references_for_map(*snap, false);
}

std::vector<std::pair<std::string, std::string>> BAASProcedure::validate_feature_references_for_map(
        const ProcedureMap& map,
        bool log_missing
)
{
    std::vector<std::pair<std::string, std::string>> missing;
    const auto feature_snap = BAASFeature::snapshot();
    const bool has_loaded_features = feature_snap && !feature_snap->empty();
    for (const auto& [proc_name, proc] : map) {
        for (const auto& feature_name : proc->referenced_features()) {
            const bool found = feature_snap && feature_snap->find(feature_name) != feature_snap->end();
            if (!found) {
                missing.emplace_back(proc_name, feature_name);
                if (log_missing) {
                    if (has_loaded_features) {
                        BAAS_LOG_ERROR(
                                kLog,
                                "procedure.missing_feature_reference",
                                "procedure",
                                proc_name,
                                "feature",
                                feature_name
                        );
                    } else {
                        BAAS_LOG_WARN(
                                kLog,
                                "procedure.missing_feature_reference",
                                "procedure",
                                proc_name,
                                "feature",
                                feature_name
                        );
                    }
                }
            }
        }
    }
    return missing;
}

int BAASProcedure::load_from_json(
        const std::filesystem::path& json_path,
        ProcedureMap& staged
)
{
    BAASConfig proc_file(json_path, false);
    const nlohmann::json& j = proc_file.get_config();
    if (!j.is_object()) {
        throw ValueError(
                "Procedure file must contain a JSON object: " + BAASTextUtil::path_to_utf8(json_path)
        );
    }

    int loaded = 0;
    for (const auto& item : j.items()) {
        if (staged.find(item.key()) != staged.end()) {
            BAAS_LOG_ERROR(kLog, "procedure.duplicate", "name", item.key(), "path", json_path);
            continue;
        }
        auto temp = std::make_unique<BAASConfig>(item.value());
        auto created = create_procedure(item.key(), std::move(temp));
        if (created) {
            staged.emplace(item.key(), std::move(created));
            ++loaded;
        }
    }
    return loaded;
}

std::shared_ptr<const BaseProcedure> BAASProcedure::create_procedure(
        const std::string& procedure_name,
        std::unique_ptr<BAASConfig> cfg
)
{
    const int tp = cfg->getInt("procedure_type", BAAS_PROCEDURE_TYPE_APPEAR_THEN_CLICK);
    std::shared_ptr<BaseProcedure> proc;
    switch (tp) {
        case -1:
            proc = std::make_shared<BaseProcedure>(std::move(cfg));
            break;
        case BAAS_PROCEDURE_TYPE_APPEAR_THEN_CLICK:
            proc = std::make_shared<AppearThenClickProcedure>(std::move(cfg));
            break;
        default:
            BAAS_LOG_ERROR(kLog, "procedure.unknown_type", "name", procedure_name, "type", tp);
            return nullptr;
    }
    proc->set_name(procedure_name);
    return proc;
}

BAAS_NAMESPACE_END
