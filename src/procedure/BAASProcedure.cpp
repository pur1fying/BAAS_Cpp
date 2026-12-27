#include "procedure/BAASProcedure.h"

#include <cassert>

#include "BAASGlobals.h"
#include "log/BAASModuleLogger.h"
#include "procedure/AppearThenClickProcedure.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("procedure");

} // namespace

std::map<std::string, std::unique_ptr<BaseProcedure>> BAASProcedure::procedures;

void BAASProcedure::clear() noexcept
{
    procedures.clear();
}

void BAASProcedure::load()
{
    procedures.clear();
    if (!std::filesystem::exists(BAAS_PROCEDURE_DIR)) {
        BAAS_LOG_ERROR(kLog, "procedure.dir_missing", "path", BAAS_PROCEDURE_DIR);
        return;
    }

    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(BAAS_PROCEDURE_DIR)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json(entry.path());
        }
    }
    BAAS_LOG_INFO(kLog, "procedure.loaded", "count", total_loaded);
}

bool BAASProcedure::contains(const std::string& procedure_name) noexcept
{
    return procedures.find(procedure_name) != procedures.end();
}

const BaseProcedure& BAASProcedure::get_procedure(const std::string& procedure_name)
{
    auto it = procedures.find(procedure_name);
    if (it == procedures.end()) {
        throw BAASProcedureError("Procedure [ " + procedure_name + " ] not found");
    }
    return *it->second;
}

std::vector<std::string> BAASProcedure::get_procedure_list()
{
    std::vector<std::string> names;
    names.reserve(procedures.size());
    for (const auto& [name, _] : procedures) {
        names.push_back(name);
    }
    return names;
}

int BAASProcedure::load_from_json(const std::filesystem::path& json_path)
{
    BAASConfig proc_file(json_path, false);
    const nlohmann::json& j = proc_file.get_config();
    assert(j.is_object());

    int loaded = 0;
    for (const auto& item : j.items()) {
        if (procedures.find(item.key()) != procedures.end()) {
            BAAS_LOG_ERROR(kLog, "procedure.duplicate", "name", item.key(), "path", json_path);
            continue;
        }
        auto temp = std::make_unique<BAASConfig>(item.value());
        auto created = create_procedure(item.key(), std::move(temp));
        if (created) {
            procedures.emplace(item.key(), std::move(created));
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
