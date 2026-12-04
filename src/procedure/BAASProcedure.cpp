#include "procedure/BAASProcedure.h"

#include <cassert>

#include "BAASGlobals.h"
#include "BAASLogger.h"
#include "procedure/AppearThenClickProcedure.h"

BAAS_NAMESPACE_BEGIN

std::map<std::string, std::unique_ptr<BaseProcedure>> BAASProcedure::procedures;

void BAASProcedure::clear() noexcept
{
    procedures.clear();
}

void BAASProcedure::load()
{
    procedures.clear();
    if (!std::filesystem::exists(BAAS_PROCEDURE_DIR)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Procedure Dir :");
            BAASGlobalLogger->Path(BAAS_PROCEDURE_DIR, 3);
            BAASGlobalLogger->BAASError("not exists.");
        }
        return;
    }

    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(BAAS_PROCEDURE_DIR)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json(entry.path());
        }
    }
    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->BAASInfo("Totally loaded [ " + std::to_string(total_loaded) + " ] procedures");
    }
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
    BAASConfig proc_file(json_path, BAASGlobalLogger);
    const nlohmann::json& j = proc_file.get_config();
    assert(j.is_object());

    int loaded = 0;
    for (const auto& item : j.items()) {
        if (procedures.find(item.key()) != procedures.end()) {
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASError("Procedure [ " + item.key() + " ] already exists");
            }
            continue;
        }
        auto temp = std::make_unique<BAASConfig>(item.value(), BAASGlobalLogger);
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
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASError("Procedure Type [ " + std::to_string(tp) + " ] not found");
            }
            return nullptr;
    }
    proc->set_name(procedure_name);
    return proc;
}

BAAS_NAMESPACE_END
