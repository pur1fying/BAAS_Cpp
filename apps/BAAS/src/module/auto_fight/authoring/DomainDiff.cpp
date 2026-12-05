#include "module/auto_fight/authoring/DomainDiff.h"

#include <algorithm>
#include <set>

#include "module/auto_fight/workflow/AuthoringHash.h"

BAAS_NAMESPACE_BEGIN

namespace {

using OrderedJson = nlohmann::ordered_json;

std::string value_digest(const OrderedJson& val)
{
    if (val.is_null()) {
        return "null";
    }
    if (val.is_string()) {
        return val.get<std::string>();
    }
    if (val.is_boolean() || val.is_number()) {
        return val.dump();
    }
    return "sha256:" + sha256_hex(val.dump());
}

void diff_named_section(
        const OrderedJson& before_doc,
        const OrderedJson& after_doc,
        const std::string& section_key,
        const std::string& element_kind,
        std::vector<DomainDiffEntry>& out
)
{
    const OrderedJson empty_obj = OrderedJson::object();
    const OrderedJson& left = (before_doc.contains(section_key) && before_doc[section_key].is_object())
            ? before_doc[section_key]
            : empty_obj;
    const OrderedJson& right = (after_doc.contains(section_key) && after_doc[section_key].is_object())
            ? after_doc[section_key]
            : empty_obj;

    std::set<std::string> all_names;
    std::vector<std::string> left_order;
    std::vector<std::string> right_order;
    for (const auto& [k, _] : left.items()) {
        all_names.insert(k);
        left_order.push_back(k);
    }
    for (const auto& [k, _] : right.items()) {
        all_names.insert(k);
        right_order.push_back(k);
    }

    for (const auto& name : all_names) {
        const bool in_l = left.contains(name);
        const bool in_r = right.contains(name);
        if (!in_l && in_r) {
            out.push_back({
                .element_kind = element_kind,
                .element_id = name,
                .change_kind = "created",
                .field = "",
                .before_digest = "",
                .after_digest = value_digest(right[name]),
            });
        } else if (in_l && !in_r) {
            out.push_back({
                .element_kind = element_kind,
                .element_id = name,
                .change_kind = "deleted",
                .field = "",
                .before_digest = value_digest(left[name]),
                .after_digest = "",
            });
        } else if (left[name].dump() != right[name].dump()) {
            out.push_back({
                .element_kind = element_kind,
                .element_id = name,
                .change_kind = "modified",
                .field = section_key,
                .before_digest = value_digest(left[name]),
                .after_digest = value_digest(right[name]),
            });
        }
    }

    if (left_order.size() == right_order.size() && left_order != right_order) {
        std::vector<std::string> ls = left_order;
        std::vector<std::string> rs = right_order;
        std::sort(ls.begin(), ls.end());
        std::sort(rs.begin(), rs.end());
        if (ls == rs) {
            out.push_back({
                .element_kind = "workflow",
                .element_id = section_key,
                .change_kind = "reordered",
                .field = section_key,
                .before_digest = value_digest(OrderedJson(left_order)),
                .after_digest = value_digest(OrderedJson(right_order)),
            });
        }
    }
}

} // namespace

std::vector<DomainDiffEntry> compute_domain_diff(
        const nlohmann::ordered_json& before_doc,
        const nlohmann::ordered_json& after_doc
)
{
    std::vector<DomainDiffEntry> out;
    for (const std::string root_field : {
            "start_state", "battle_type", "formation", "yolo_setting", "BossHealth", "BattleTime"}) {
        const bool has_l = before_doc.contains(root_field);
        const bool has_r = after_doc.contains(root_field);
        if (!has_l && !has_r) {
            continue;
        }
        const OrderedJson lval = has_l ? before_doc[root_field] : OrderedJson(nullptr);
        const OrderedJson rval = has_r ? after_doc[root_field] : OrderedJson(nullptr);
        if (lval.dump() != rval.dump()) {
            out.push_back({
                .element_kind = "workflow",
                .element_id = "root",
                .change_kind = !has_l ? "created" : (!has_r ? "deleted" : "modified"),
                .field = root_field,
                .before_digest = has_l ? value_digest(lval) : "",
                .after_digest = has_r ? value_digest(rval) : "",
            });
        }
    }

    diff_named_section(before_doc, after_doc, "actions", "action", out);
    diff_named_section(before_doc, after_doc, "conditions", "condition", out);
    diff_named_section(before_doc, after_doc, "states", "state", out);
    return out;
}

nlohmann::ordered_json domain_diff_to_json(const std::vector<DomainDiffEntry>& entries)
{
    OrderedJson arr = OrderedJson::array();
    for (const auto& entry : entries) {
        arr.push_back({
            {"element_kind", entry.element_kind},
            {"element_id", entry.element_id},
            {"change_kind", entry.change_kind},
            {"field", entry.field},
            {"before_digest", entry.before_digest},
            {"after_digest", entry.after_digest},
        });
    }
    return arr;
}

BAAS_NAMESPACE_END
