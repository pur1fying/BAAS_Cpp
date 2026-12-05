#ifndef BAAS_CPP_PROCEDURE_BAASPROCEDURE_H_
#define BAAS_CPP_PROCEDURE_BAASPROCEDURE_H_

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "BAASExceptions.h"
#include "procedure/BaseProcedure.h"

BAAS_NAMESPACE_BEGIN

class BAASProcedure {
public:
    static void load();

    static void clear() noexcept;

    [[nodiscard]] static bool contains(const std::string& procedure_name) noexcept;

    static const BaseProcedure& get_procedure(const std::string& procedure_name);

    static std::vector<std::string> get_procedure_list();

private:
    static int load_from_json(const std::filesystem::path& json_path);

    static std::unique_ptr<BaseProcedure> create_procedure(
            const std::string& procedure_name,
            std::unique_ptr<BAASConfig> cfg
    );

    static std::map<std::string, std::unique_ptr<BaseProcedure>> procedures;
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
