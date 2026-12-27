#ifndef BAAS_CPP_PROCEDURE_BAASPROCEDURE_H_
#define BAAS_CPP_PROCEDURE_BAASPROCEDURE_H_

#include <filesystem>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "procedure/BaseProcedure.h"

BAAS_NAMESPACE_BEGIN

class BAASProcedure {
public:
    static void load();

    static void clear() noexcept;

    [[nodiscard]] static bool contains(const std::string& procedure_name);

    static const BaseProcedure& get_procedure(const std::string& procedure_name);

    static std::vector<std::string> get_procedure_list();

    // Returns (procedure_name, missing_feature_name) pairs for any referenced feature not in BAASFeature.
    [[nodiscard]] static std::vector<std::pair<std::string, std::string>> validate_feature_references();

private:
    using ProcedureMap = std::map<std::string, std::unique_ptr<BaseProcedure>>;

    static int load_from_json(
            const std::filesystem::path& json_path,
            ProcedureMap& staged
    );

    static std::unique_ptr<BaseProcedure> create_procedure(
            const std::string& procedure_name,
            std::unique_ptr<BAASConfig> cfg
    );

    static std::vector<std::pair<std::string, std::string>> validate_feature_references_locked(
            const ProcedureMap& map,
            bool log_missing
    );

    static ProcedureMap procedures;
    static std::shared_mutex procedures_mutex_;
};

class BAASProcedureError : public BAASException {
public:
    explicit BAASProcedureError(const std::string& message)
        : BAASException(message)
    {
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_PROCEDURE_BAASPROCEDURE_H_
