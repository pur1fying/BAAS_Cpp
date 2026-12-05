#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_DOMAINDIFF_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_DOMAINDIFF_H_

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct DomainDiffEntry {
    std::string element_kind; // "workflow" | "state" | "action" | "condition"
    std::string element_id;
    std::string change_kind;  // "created" | "deleted" | "modified" | "reordered"
    std::string field;
    std::string before_digest;
    std::string after_digest;
};

std::vector<DomainDiffEntry> compute_domain_diff(
        const nlohmann::ordered_json& before_doc,
        const nlohmann::ordered_json& after_doc
);

nlohmann::ordered_json domain_diff_to_json(const std::vector<DomainDiffEntry>& entries);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_DOMAINDIFF_H_
