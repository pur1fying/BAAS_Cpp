#include "module/auto_fight/workflow/SchemaService.h"

#include <algorithm>
#include <vector>

#include "module/auto_fight/workflow/Definition.h"
#include "module/auto_fight/workflow/WorkflowNames.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

BAAS_NAMESPACE_BEGIN

namespace {

using OrderedJson = nlohmann::ordered_json;

template<class Array>
OrderedJson enum_array(const Array& values)
{
    OrderedJson arr = OrderedJson::array();
    for (const auto& v : values) {
        arr.push_back(v);
    }
    return arr;
}

struct LiveDraftContext {
    std::vector<std::string> profile_skills;
    std::vector<std::string> draft_skills;
    std::vector<std::string> yolo_models;
    std::vector<std::string> yolo_classes;
    std::vector<std::string> draft_front;
    std::vector<std::string> ocr_models;
    std::vector<std::string> state_names;
    std::vector<std::string> action_names;
    std::vector<std::string> condition_names;
    int max_slots = 3;
};

LiveDraftContext collect_context(const SchemaQueryOptions& options)
{
    LiveDraftContext ctx;
    const auto& res = workflow_resources();
    ctx.ocr_models = res.ocr_models;
    ctx.max_slots = static_cast<int>(res.skill_cost_regions.size());

    const std::string profile = options.server + "." + options.language;
    const auto skill_it = res.skills.find(profile);
    if (skill_it != res.skills.end()) {
        for (const auto& [name, _] : skill_it->second) {
            ctx.profile_skills.push_back(name);
        }
    }

    std::string active_model = "best.onnx";
    for (const auto& [model_name, _] : res.models) {
        ctx.yolo_models.push_back(model_name);
    }

    if (!options.workflow_json.empty()) {
        const WorkflowParseOptions parse_opts{
            .EmulatorServer = options.server,
            .EmulatorLanguage = options.language,
            .error_mode = WorkflowParseErrorMode::ALL,
        };
        const WorkflowModel parsed = parse_workflow(options.workflow_json, parse_opts);
        if (parsed.yolo.has_value() && !parsed.yolo->model.empty()) {
            active_model = parsed.yolo->model;
        }
        if (parsed.formation.all_appeared_skills.has_value()) {
            ctx.draft_skills = *parsed.formation.all_appeared_skills;
        }
        if (parsed.formation.front.has_value()) {
            ctx.draft_front = *parsed.formation.front;
        }
        if (parsed.formation.slot_count.has_value() && *parsed.formation.slot_count > 0) {
            ctx.max_slots = *parsed.formation.slot_count;
        }
        for (const auto& [name, _] : parsed.states) {
            ctx.state_names.push_back(name);
        }
        for (const auto& [name, _] : parsed.actions) {
            ctx.action_names.push_back(name);
        }
        for (const auto& [name, _] : parsed.conditions) {
            ctx.condition_names.push_back(name);
        }
    }

    const auto model_it = res.models.find(active_model);
    if (model_it != res.models.end()) {
        ctx.yolo_classes = model_it->second.classes;
    } else if (!res.models.empty()) {
        ctx.yolo_classes = res.models.begin()->second.classes;
    }

    return ctx;
}

OrderedJson string_or_enum_schema(const std::vector<std::string>& choices)
{
    OrderedJson schema = {{"type", "string"}};
    if (!choices.empty()) {
        schema["enum"] = choices;
    }
    return schema;
}

OrderedJson ocr_region_schema()
{
    return {
        {"type", "array"},
        {"items", {{"type", "integer"}}},
        {"minItems", 4},
        {"maxItems", 4},
    };
}

OrderedJson build_action_step_schema(const LiveDraftContext& ctx, const std::string& filter_type)
{
    const auto& skill_choices = ctx.draft_skills.empty() ? ctx.profile_skills : ctx.draft_skills;
    const auto& front_choices = ctx.draft_front.empty() ? ctx.yolo_classes : ctx.draft_front;

    OrderedJson variants = OrderedJson::array();

    auto push_if = [&](const std::string& wire_t, OrderedJson obj) {
        if (filter_type.empty() || filter_type == wire_t) {
            variants.push_back(std::move(obj));
        }
    };

    push_if("acc", {
        {"type", "object"},
        {"required", {"t", "op"}},
        {"properties", {
            {"t", {{"const", "acc"}}},
            {"op", {{"type", "string"}, {"enum", enum_array(ACC_OP_NAMES)}}},
            {"desc", {{"type", "string"}}},
        }},
    });

    push_if("auto", {
        {"type", "object"},
        {"required", {"t", "op"}},
        {"properties", {
            {"t", {{"const", "auto"}}},
            {"op", {{"type", "string"}, {"enum", enum_array(AUTO_OP_NAMES)}}},
            {"desc", {{"type", "string"}}},
        }},
    });

    push_if("skip_animation", {
        {"type", "object"},
        {"required", {"t"}},
        {"properties", {
            {"t", {{"const", "skip_animation"}}},
            {"timeout", {{"type", "number"}, {"default", 3.0}}},
            {"desc", {{"type", "string"}}},
        }},
    });

    push_if("restart", {
        {"type", "object"},
        {"required", {"t"}},
        {"properties", {
            {"t", {{"const", "restart"}}},
            {"desc", {{"type", "string"}}},
        }},
    });

    push_if("skill", {
        {"type", "object"},
        {"required", {"t", "op"}},
        {"properties", {
            {"t", {{"const", "skill"}}},
            {"op", {{"type", "string"}, {"enum", enum_array(RELEASE_OP_NAMES)}}},
            {"skill_n", string_or_enum_schema(skill_choices)},
            {"l_rel_idx", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2}}},
            {"target", {
                {"type", "object"},
                {"required", {"op"}},
                {"properties", {
                    {"op", {{"type", "string"}, {"enum", enum_array(TARGET_OP_NAMES)}}},
                    {"x", {{"type", "number"}}},
                    {"y", {{"type", "number"}}},
                    {"obj", {{"type", "array"}, {"minItems", 1}, {"items", string_or_enum_schema(front_choices)}}},
                }},
            }},
            {"check", {
                {"type", "object"},
                {"required", {"op"}},
                {"properties", {
                    {"op", {{"type", "string"}, {"enum", enum_array(CHECK_OP_NAMES)}}},
                    {"value", {{"type", "number"}}},
                    {"timeout", {{"type", "integer"}}},
                }},
            }},
            {"desc", {{"type", "string"}}},
        }},
    });

    if (variants.size() == 1) {
        return variants[0];
    }
    return {{"oneOf", std::move(variants)}};
}

OrderedJson build_condition_schema(const LiveDraftContext& ctx, const std::string& filter_type)
{
    const auto& skill_choices = ctx.draft_skills.empty() ? ctx.profile_skills : ctx.draft_skills;
    OrderedJson cond_refs = {
        {"type", "array"},
        {"items", string_or_enum_schema(ctx.condition_names)},
    };

    OrderedJson variants = OrderedJson::array();
    auto push_if = [&](const std::string& wire_t, OrderedJson obj) {
        if (filter_type.empty() || filter_type == wire_t) {
            variants.push_back(std::move(obj));
        }
    };

    push_if("cost", {
        {"type", "object"},
        {"required", {"type", "op"}},
        {"properties", {
            {"type", {{"const", "cost"}}},
            {"op", {{"type", "string"}, {"enum", enum_array(NUMERIC_OP_NAMES)}}},
            {"value", {{"type", "number"}}},
            {"range", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
            {"timeout", {{"type", "integer"}}},
            {"desc", {{"type", "string"}}},
            {"and", cond_refs},
            {"or", cond_refs},
        }},
    });

    push_if("boss_health", {
        {"type", "object"},
        {"required", {"type", "op"}},
        {"properties", {
            {"type", {{"const", "boss_health"}}},
            {"op", {{"type", "string"}, {"enum", enum_array(HEALTH_OP_NAMES)}}},
            {"value", {{"type", "number"}}},
            {"range", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
            {"timeout", {{"type", "integer"}}},
            {"desc", {{"type", "string"}}},
            {"and", cond_refs},
            {"or", cond_refs},
        }},
    });

    push_if("skill_name", {
        {"type", "object"},
        {"required", {"type", "op", "name"}},
        {"properties", {
            {"type", {{"const", "skill_name"}}},
            {"op", {{"type", "string"}, {"enum", enum_array(SKILL_NAME_OP_NAMES)}}},
            {"name", string_or_enum_schema(skill_choices)},
            {"p", {{"type", "integer"}, {"minimum", 0}, {"maximum", std::max(0, ctx.max_slots - 1)}}},
            {"timeout", {{"type", "integer"}}},
            {"desc", {{"type", "string"}}},
            {"and", cond_refs},
            {"or", cond_refs},
        }},
    });

    push_if("battle_time", {
        {"type", "object"},
        {"required", {"type", "op"}},
        {"properties", {
            {"type", {{"const", "battle_time"}}},
            {"op", {{"type", "string"}, {"enum", enum_array(NUMERIC_OP_NAMES)}}},
            {"value", {{"type", "number"}}},
            {"range", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
            {"timeout", {{"type", "integer"}}},
            {"desc", {{"type", "string"}}},
            {"and", cond_refs},
            {"or", cond_refs},
        }},
    });

    for (const std::string comb : {"and_combined", "or_combined"}) {
        push_if(comb, {
            {"type", "object"},
            {"required", {"type"}},
            {"properties", {
                {"type", {{"const", comb}}},
                {"timeout", {{"type", "integer"}}},
                {"desc", {{"type", "string"}}},
                {"and", cond_refs},
                {"or", cond_refs},
            }},
        });
    }

    if (variants.size() == 1) {
        return variants[0];
    }
    return {{"oneOf", std::move(variants)}};
}

OrderedJson build_transition_schema(const LiveDraftContext& ctx)
{
    return {
        {"type", "object"},
        {"required", {"condition", "next"}},
        {"properties", {
            {"condition", string_or_enum_schema(ctx.condition_names)},
            {"next", string_or_enum_schema(ctx.state_names)},
        }},
    };
}

OrderedJson build_state_schema(const LiveDraftContext& ctx)
{
    return {
        {"type", "object"},
        {"properties", {
            {"desc", {{"type", "string"}}},
            {"action", string_or_enum_schema(ctx.action_names)},
            {"transitions", {{"type", "array"}, {"items", build_transition_schema(ctx)}}},
            {"default_transition", string_or_enum_schema(ctx.state_names)},
            {"action_fail_transition", string_or_enum_schema(ctx.state_names)},
        }},
    };
}

} // namespace

nlohmann::ordered_json build_contextual_schema(const SchemaQueryOptions& options)
{
    const LiveDraftContext ctx = collect_context(options);
    OrderedJson body;

    std::string step_filter;
    std::string cond_filter;
    if (options.partial_input.is_object()) {
        if (options.partial_input.contains("t") && options.partial_input["t"].is_string()) {
            step_filter = options.partial_input["t"].get<std::string>();
        }
        if (options.partial_input.contains("type") && options.partial_input["type"].is_string()) {
            cond_filter = options.partial_input["type"].get<std::string>();
        }
    }

    if (options.target == "action_step") {
        body = build_action_step_schema(ctx, step_filter);
    } else if (options.target == "action") {
        body = {
            {"type", "array"},
            {"items", build_action_step_schema(ctx, step_filter)},
        };
    } else if (options.target == "condition") {
        body = build_condition_schema(ctx, cond_filter);
    } else if (options.target == "transition") {
        body = build_transition_schema(ctx);
    } else if (options.target == "state") {
        body = build_state_schema(ctx);
    } else {
        body = {
            {"type", "object"},
            {"required", {"formation", "start_state", "actions", "conditions", "states"}},
            {"properties", {
                {"name", {{"type", "string"}}},
                {"video_link", {{"type", "string"}}},
                {"battle_type", {{"type", "string"}, {"enum", {"normal", "infinite_assault"}}}},
                {"yolo_setting", {
                    {"type", "object"},
                    {"properties", {
                        {"model", string_or_enum_schema(ctx.yolo_models)},
                        {"nms_type", {{"type", "string"}, {"enum", {"group", "whole", "no"}}}},
                        {"update_interval", {{"type", "integer"}}},
                    }},
                }},
                {"BossHealth", {
                    {"type", "object"},
                    {"properties", {
                        {"current_ocr_region", ocr_region_schema()},
                        {"max_ocr_region", ocr_region_schema()},
                        {"ocr_region", ocr_region_schema()},
                        {"ocr_model_name", string_or_enum_schema(ctx.ocr_models)},
                    }},
                }},
                {"BattleTime", {
                    {"type", "object"},
                    {"properties", {
                        {"time_format", {{"type", "integer"}, {"enum", {0, 1}}}},
                        {"ocr_region", ocr_region_schema()},
                        {"ocr_model_name", string_or_enum_schema(ctx.ocr_models)},
                    }},
                }},
                {"formation", {
                    {"type", "object"},
                    {"required", {"front", "all_appeared_skills"}},
                    {"properties", {
                        {"front", {{"type", "array"}, {"items", string_or_enum_schema(ctx.yolo_classes)}}},
                        {"back", {{"type", "array"}, {"items", string_or_enum_schema(ctx.profile_skills)}}},
                        {"slot_count", {{"type", "integer"}, {"minimum", 1}, {"maximum", ctx.max_slots}}},
                        {"all_appeared_skills", {{"type", "array"}, {"items", string_or_enum_schema(ctx.profile_skills)}}},
                    }},
                }},
                {"start_state", string_or_enum_schema(ctx.state_names)},
                {"actions", {
                    {"type", "object"},
                    {"additionalProperties", {{"type", "array"}, {"items", build_action_step_schema(ctx, {})}}},
                }},
                {"conditions", {
                    {"type", "object"},
                    {"additionalProperties", build_condition_schema(ctx, {})},
                }},
                {"states", {
                    {"type", "object"},
                    {"additionalProperties", build_state_schema(ctx)},
                }},
            }},
        };
    }

    OrderedJson schema = {
        {"$schema", "https://json-schema.org/draft/2020-12/schema"},
        {"x-baas-target", options.target},
        {"x-baas-server", options.server},
        {"x-baas-language", options.language},
        {"x-baas-resource-identity", workflow_resources().identity},
        {"x-baas-schema-completeness", "contextual-aid-only"},
    };
    for (auto& [k, v] : body.items()) {
        schema[k] = std::move(v);
    }
    return schema;
}

BAAS_NAMESPACE_END
