#include "procedure/BAASProcedure.h"

#include <cassert>
#include <mutex>

#include "BAASGlobals.h"
#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"
#include "procedure/AppearThenClickProcedure.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("procedure");

} // namespace

BAASProcedure::ProcedureMap BAASProcedure::procedures;
std::shared_mutex BAASProcedure::procedures_mutex_;

void BAASProcedure::clear() noexcept
{
    try {
        std::unique_lock<std::shared_mutex> lock(procedures_mutex_);
        procedures.clear();
    } catch (...) {
    }
}

void BAASProcedure::load()
{
    if (!std::filesystem::exists(BAAS_PROCEDURE_DIR)) {
        {
            std::unique_lock<std::shared_mutex> lock(procedures_mutex_);
            procedures.clear();
        }
        BAAS_LOG_ERROR(kLog, "procedure.dir_missing", "path", BAAS_PROCEDURE_DIR);
        return;
    }

    ProcedureMap staged;
    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(BAAS_PROCEDURE_DIR)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json(entry.path(), staged);
        }
    }

    const auto missing = validate_feature_references_locked(staged, true);
    {
        std::unique_lock<std::shared_mutex> lock(procedures_mutex_);
        procedures.swap(staged);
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

bool BAASProcedure::contains(const std::string& procedure_name)
{
    std::shared_lock<std::shared_mutex> lock(procedures_mutex_);
    return procedures.find(procedure_name) != procedures.end();
}

const BaseProcedure& BAASProcedure::get_procedure(const std::string& procedure_name)
{
    std::shared_lock<std::shared_mutex> lock(procedures_mutex_);
    auto it = procedures.find(procedure_name);
    if (it == procedures.end()) {
        throw BAASProcedureError("Procedure [ " + procedure_name + " ] not found");
    }
    return *it->second;
}

std::vector<std::string> BAASProcedure::get_procedure_list()
{
    std::shared_lock<std::shared_mutex> lock(procedures_mutex_);
    std::vector<std::string> names;
    names.reserve(procedures.size());
    for (const auto& [name, _] : procedures) {
        names.push_back(name);
    }
    return names;
}

std::vector<std::pair<std::string, std::string>> BAASProcedure::validate_feature_references()
{
    std::shared_lock<std::shared_mutex> lock(procedures_mutex_);
    return validate_feature_references_locked(procedures, false);
}

std::vector<std::pair<std::string, std::string>> BAASProcedure::validate_feature_references_locked(
        const ProcedureMap& map,
        bool log_missing
)
{
    std::vector<std::pair<std::string, std::string>> missing;
    const bool has_loaded_features = !BAASFeature::get_feature_list().empty();
    for (const auto& [proc_name, proc] : map) {
        for (const auto& feature_name : proc->referenced_features()) {
            if (!BAASFeature::contains(feature_name)) {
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
    assert(j.is_object());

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

std::unique_ptr<BaseProcedure> BAASProcedure::create_procedure(
        const std::string& procedure_name,
        std::unique_ptr<BAASConfig> cfg
)
{
    const int tp = cfg->getInt("procedure_type", BAAS_PROCEDURE_TYPE_APPEAR_THEN_CLICK);
    std::unique_ptr<BaseProcedure> proc;
    switch (tp) {
        case -1:
            proc = std::make_unique<BaseProcedure>(std::move(cfg));
            break;
        case BAAS_PROCEDURE_TYPE_APPEAR_THEN_CLICK:
            proc = std::make_unique<AppearThenClickProcedure>(std::move(cfg));
            break;
        default:
            BAAS_LOG_ERROR(kLog, "procedure.unknown_type", "name", procedure_name, "type", tp);
            return nullptr;
    }
    proc->set_name(procedure_name);
    return proc;
}

BAAS_NAMESPACE_END
