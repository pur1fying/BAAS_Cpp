#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "baas_afw_wasm.h"
#include "module/auto_fight/authoring/AtomicFile.h"
#include "module/auto_fight/authoring/AuthoringService.h"
#include "module/auto_fight/authoring/BatchExecutor.h"
#include "module/auto_fight/authoring/DraftStore.h"
#include "module/auto_fight/authoring/EditableWorkflow.h"
#include "module/auto_fight/authoring/FileCommitter.h"
#include "module/auto_fight/authoring/OperationCodec.h"
#include "module/auto_fight/authoring/PathPolicy.h"
#include "module/auto_fight/authoring/RecoveryStore.h"
#include "module/auto_fight/workflow/AuthoringHash.h"
#include "module/auto_fight/workflow/RuleCatalog.h"
#include "module/auto_fight/workflow/SchemaService.h"

namespace {

using namespace baas;
using Json = nlohmann::json;
using OrderedJson = nlohmann::ordered_json;

void require(bool cond, const std::string& msg)
{
    if (!cond) {
        throw std::runtime_error("WorkflowAuthoringTest failed: " + msg);
    }
}

Json call_wasm_abi(const OrderedJson& req)
{
    const std::string utf8 = req.dump();
    std::uint32_t out_len = 0;
    char* raw = baas_afw_invoke(utf8.data(), static_cast<std::uint32_t>(utf8.size()), &out_len);
    require(raw != nullptr && out_len > 0, "baas_afw_invoke returned non-empty buffer");
    const std::string resp_str(raw, out_len);
    baas_afw_free(raw);
    return Json::parse(resp_str);
}

void assert_no_forbidden_smart_keys(const Json& node)
{
    if (node.is_object()) {
        for (const auto& [k, v] : node.items()) {
            require(k != "fix_id" && k != "suggested_patch" && k != "auto_fix" &&
                    k != "migration_command" && k != "recommended_strategy",
                    "forbidden smart key present: " + k);
            assert_no_forbidden_smart_keys(v);
        }
    } else if (node.is_array()) {
        for (const auto& item : node) {
            assert_no_forbidden_smart_keys(item);
        }
    }
}

void test_sha256_vectors()
{
    require(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "SHA-256 empty string vector");
    require(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256 'abc' vector");
    require(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
            "SHA-256 multi-block vector");
}

void test_lossless_edits_and_reference_safe_renames()
{
    OrderedJson initial = {
        {"name", "Hovercraft_Insane_P1"},
        {"video_link", "https://example.com/axis"},
        {"x_custom_meta", {{"author", "sensei"}, {"tags", {"insane", "p1"}}}},
        {"battle_type", "normal"},
        {"formation", {
            {"front", {"Kayoko", "Mika"}},
            {"back", {"Himari", "Ako"}},
            {"slot_count", 3},
            {"all_appeared_skills", {"Ako", "Himari", "Mika", "Kayoko"}}
        }},
        {"start_state", "opening"},
        {"actions", {
            {"buff_mika", OrderedJson::array({
                {
                    {"t", "skill"},
                    {"op", "name"},
                    {"skill_n", "Ako"},
                    {"target", {{"op", "yolo_c_p"}, {"obj", {"Mika"}}}}
                }
            })}
        }},
        {"conditions", {
            {"cost_6", {{"type", "cost"}, {"op", "over"}, {"value", 6.0}, {"timeout", 5000}}},
            {"combo_ready", {{"type", "and_combined"}, {"and", {"cost_6"}}}}
        }},
        {"states", {
            {"opening", {
                {"desc", "Wait for 6 cost then buff"},
                {"x_node_pos", {120, 240}},
                {"action", "buff_mika"},
                {"transitions", OrderedJson::array({
                    {{"condition", "combo_ready"}, {"next", "finish"}}
                })},
                {"default_transition", "finish"},
                {"action_fail_transition", "recover"}
            }},
            {"recover", {{"default_transition", "opening"}}},
            {"finish", OrderedJson::object()}
        }}
    };

    const std::string raw_init = initial.dump(2) + "\n";
    const WorkflowParseOptions opts{.EmulatorServer = "Global", .EmulatorLanguage = "zh-tw", .error_mode = WorkflowParseErrorMode::ALL};
    std::vector<WorkflowErrors> errs;
    auto wf = EditableWorkflow::from_json_bytes(raw_init, opts, 0, errs);
    require(wf.has_value() && !wf->model().has_errors(), "initial workflow valid on Global/zh-tw");

    // 1. Referenced delete must be rejected without cascading or changing revision.
    {
        OperationBatch bad_del = {DeleteActionOp{"buff_mika"}};
        const auto del_res = execute_operation_batch(*wf, bad_del, false);
        require(!del_res.applied && del_res.has_errors && wf->revision() == 0,
                "referenced action delete blocked without changing revision");
        require(del_res.errors.front().code == "ELEMENT_REFERENCED" &&
                !del_res.errors.front().related_paths.empty(),
                "ELEMENT_REFERENCED reports referencing state path");
        require(wf->raw_json() == raw_init, "raw_json byte-for-byte unchanged on rejected delete");
    }

    // 2. Reference-safe rename of state, action, and condition in one atomic batch.
    {
        OrderedJson ops_json = OrderedJson::array({
            {{"op", "rename_state"}, {"old_name", "opening"}, {"new_name", "phase1_entry"}},
            {{"op", "rename_state"}, {"old_name", "finish"}, {"new_name", "victory"}},
            {{"op", "rename_action"}, {"old_name", "buff_mika"}, {"new_name", "cast_ako_on_mika"}},
            {{"op", "rename_condition"}, {"old_name", "cost_6"}, {"new_name", "cost_at_least_6"}},
            {{"op", "update_condition"}, {"name", "cost_at_least_6"}, {"fields", {{"value", 6.5}}}},
        });
        OperationBatch batch;
        std::vector<WorkflowErrors> dec_errs;
        require(decode_operation_batch(ops_json, batch, dec_errs), "decode atomic rename batch");
        const auto res = execute_operation_batch(*wf, batch, false, 0);
        require(res.applied && !res.has_errors && res.revision == 1, "atomic rename batch applied");

        const auto& doc = wf->document();
        require(doc["name"] == "Hovercraft_Insane_P1" &&
                doc["video_link"] == "https://example.com/axis" &&
                doc["x_custom_meta"]["author"] == "sensei" &&
                doc["formation"]["back"] == OrderedJson::array({"Himari", "Ako"}) &&
                doc["states"]["phase1_entry"]["x_node_pos"] == OrderedJson::array({120, 240}),
                "unknown top-level and state extension fields preserved losslessly");
        require(doc["start_state"] == "phase1_entry", "start_state updated by rename_state");
        require(doc["states"]["recover"]["default_transition"] == "phase1_entry",
                "incoming transition updated by rename_state");
        require(doc["states"]["phase1_entry"]["default_transition"] == "victory" &&
                doc["states"]["phase1_entry"]["transitions"][0]["next"] == "victory",
                "outgoing transitions updated by rename_state");
        require(doc["states"]["phase1_entry"]["action"] == "cast_ako_on_mika",
                "state.action updated by rename_action");
        require(doc["conditions"]["combo_ready"]["and"][0] == "cost_at_least_6",
                "combined condition 'and' updated by rename_condition");
        require(doc["conditions"]["cost_at_least_6"]["value"] == 6.5,
                "update_condition updated owned value field");
    }

    // 3. Multi-op batch where second operation introduces a semantic error rolls back op #1 too.
    const std::string rev1_raw = wf->raw_json();
    const std::string rev1_sha = wf->sha256();
    {
        OrderedJson rollback_ops = OrderedJson::array({
            {{"op", "create_state"}, {"name", "temp_orphan"}},
            {{"op", "set_state_action"}, {"state_name", "temp_orphan"}, {"action_name", "nonexistent_action"}},
        });
        OperationBatch batch;
        std::vector<WorkflowErrors> dec_errs;
        require(decode_operation_batch(rollback_ops, batch, dec_errs), "decode rollback batch");
        const auto res = execute_operation_batch(*wf, batch, false, 1);
        require(!res.applied && res.has_errors && wf->revision() == 1,
                "invalid post-batch workflow rolled back atomically");
        require(wf->raw_json() == rev1_raw && wf->sha256() == rev1_sha &&
                !wf->document()["states"].contains("temp_orphan"),
                "candidate state creation discarded on batch failure");
    }

    // 4. JSON Patch / Pointer payloads are rejected at OperationCodec boundary.
    {
        OrderedJson patch_attempt = OrderedJson::array({
            {{"op", "replace"}, {"path", "/start_state"}, {"value", "victory"}}
        });
        OperationBatch batch;
        std::vector<WorkflowErrors> dec_errs;
        require(!decode_operation_batch(patch_attempt, batch, dec_errs) &&
                dec_errs.front().code == "INVALID_OPERATION",
                "JSON Patch / Pointer rejected");
    }
}

void test_contract_c_wasm_abi()
{
    // 1. get_contract_info
    const Json info = call_wasm_abi({{"op", "get_contract_info"}});
    require(info.at("ok") == true && info.at("protocol_version") == 1, "get_contract_info ok");
    require(!info.at("baas_cpp_commit").get<std::string>().empty() &&
            info.at("resource_identity").get<std::string>().size() == 64,
            "contract identity fields populated");
    require(info.at("supported_operations").size() == 43, "all 43 typed operations listed");
    assert_no_forbidden_smart_keys(info);

    // 2. parse_workflow + get_contextual_schema + apply_operations + diff_workflow
    const OrderedJson base_wf = {
        {"formation", {{"front", {"Mika"}}, {"all_appeared_skills", {"Mika", "Ako"}}}},
        {"start_state", "s0"},
        {"actions", OrderedJson::object()},
        {"conditions", OrderedJson::object()},
        {"states", {{"s0", OrderedJson::object()}}}
    };

    const Json parsed = call_wasm_abi({
        {"op", "parse_workflow"},
        {"server", "JP"},
        {"language", "ja-jp"},
        {"raw_json", base_wf.dump()}
    });
    require(parsed.at("ok") == true && parsed.at("has_errors") == false, "WASM parse_workflow JP/ja-jp");
    require(parsed.at("outline").at("states").at(0).at("terminal_kind") == "definite_terminal",
            "outline classifies definite_terminal");
    assert_no_forbidden_smart_keys(parsed);

    const Json schema_resp = call_wasm_abi({
        {"op", "get_contextual_schema"},
        {"target", "action_step"},
        {"server", "Global"},
        {"language", "ko-kr"},
        {"raw_json", base_wf.dump()},
        {"partial_input", {{"t", "skill"}}}
    });
    require(schema_resp.at("ok") == true, "WASM get_contextual_schema ok");
    require(schema_resp.at("schema").at("x-baas-schema-completeness") == "contextual-aid-only",
            "contextual schema completeness marker");
    require(schema_resp.at("schema").at("properties").at("skill_n").at("enum") == Json::array({"Mika", "Ako"}),
            "contextual schema narrows skill_n enum to draft formation skills");
    assert_no_forbidden_smart_keys(schema_resp);

    const Json applied = call_wasm_abi({
        {"op", "apply_operations"},
        {"server", "Global"},
        {"language", "en-us"},
        {"raw_json", base_wf.dump()},
        {"operations", OrderedJson::array({
            {{"op", "create_state"}, {"name", "s1"}, {"desc", "Next phase"}},
            {{"op", "set_default_transition"}, {"state_name", "s0"}, {"target_state", "s1"}}
        })}
    });
    require(applied.at("ok") == true && applied.at("applied") == true && applied.at("revision") == 1,
            "WASM apply_operations applied");
    require(!applied.at("domain_diff").empty(), "domain_diff populated");

    const Json diff_resp = call_wasm_abi({
        {"op", "diff_workflow"},
        {"before_json", base_wf.dump()},
        {"after_json", applied.at("raw_json").get<std::string>()}
    });
    require(diff_resp.at("ok") == true && diff_resp.at("domain_diff").size() >= 2,
            "WASM diff_workflow matches applied changes");

    // 3. C ABI error boundary safety (null pointer, zero length, malformed JSON, free(nullptr))
    std::uint32_t err_len = 0;
    char* null_res = baas_afw_invoke(nullptr, 8, &err_len);
    require(null_res != nullptr && err_len > 0, "null pointer handled without crash");
    const Json null_json = Json::parse(std::string(null_res, err_len));
    baas_afw_free(null_res);
    require(null_json.at("ok") == false && null_json.at("error").at("code") == "NULL_REQUEST_POINTER",
            "NULL_REQUEST_POINTER error returned");

    char* bad_res = baas_afw_invoke("{not-json", 9, &err_len);
    const Json bad_json = Json::parse(std::string(bad_res, err_len));
    baas_afw_free(bad_res);
    require(bad_json.at("ok") == false && bad_json.at("error").at("code") == "INVALID_REQUEST_JSON",
            "INVALID_REQUEST_JSON error returned");

    baas_afw_free(nullptr);
}

void test_native_sandbox_drafts_and_recovery()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto ws = std::filesystem::temp_directory_path() / ("baas_authoring_ws_" + std::to_string(stamp));
    std::filesystem::create_directories(ws);

    try {
        std::string err_msg;
        auto policy = PathPolicy::from_workspace_root(ws, err_msg);
        require(policy.has_value(), "PathPolicy created: " + err_msg);

        ResolvedWorkspacePath resolved;
        WorkflowErrors path_err;
        require(!policy->resolve_json_path("../escape.json", resolved, path_err) &&
                path_err.code == "PARENT_TRAVERSAL_REJECTED", "blocks .. traversal");
        require(!policy->resolve_json_path("/abs/escape.json", resolved, path_err) &&
                path_err.code == "ABSOLUTE_PATH_REJECTED", "blocks leading slash");
        require(!policy->resolve_json_path("notes.txt", resolved, path_err) &&
                path_err.code == "DISALLOWED_EXTENSION", "blocks non-json extension");
        require(!policy->resolve_json_path(".baas_authoring_recovery/secret.json", resolved, path_err),
                "blocks internal recovery directory");
#ifdef _WIN32
        require(!policy->resolve_json_path("CON.json", resolved, path_err) &&
                path_err.code == "DEVICE_PATH_REJECTED", "blocks Windows CON.json");
        require(!policy->resolve_json_path("C:\\escape.json", resolved, path_err),
                "blocks Windows drive path");
#endif

        RecoveryStore recovery(ws / ".baas_authoring_recovery");
        DraftStore store(*policy, recovery);
        FileCommitter committer(store, *policy);

        DraftSnapshot created;
        WorkflowErrors store_err;
        require(store.create_minimal_draft("raids/hovercraft.json", "entry", "CN", "zh-cn", created, store_err),
                "create_minimal_draft succeeded");

        OperationBatch add_state = {
            CreateStateOp{"phase2", "Second phase"},
            SetDefaultTransitionOp{"entry", "phase2"},
        };
        const auto batch_res = store.apply_operations(created.draft_id, add_state, false, 0);
        require(batch_res.applied && batch_res.revision == 1, "draft revision incremented to 1");

        // Verify crash-recovery record was persisted with verified SHA-256.
        std::string rec_err;
        const auto rec = recovery.load_record(created.draft_id, rec_err);
        require(rec.has_value() && rec->revision == 1 && rec->lifecycle == "open",
                "open recovery record persisted");

        // First commit to new file succeeds with overwrite=false.
        const auto c1 = committer.commit_draft(created.draft_id, "", false);
        require(c1.committed && std::filesystem::is_regular_file(ws / "raids" / "hovercraft.json"),
                "first commit wrote raids/hovercraft.json");

        // Re-open from disk, edit, and verify overwrite=false is blocked on existing file!
        DraftSnapshot reopened;
        require(store.open_from_file("raids/hovercraft.json", "CN", "zh-cn", reopened, store_err),
                "reopened raids/hovercraft.json");
        const auto b2 = store.apply_operations(reopened.draft_id, {CreateStateOp{"phase3", std::nullopt}, SetDefaultTransitionOp{"phase2", "phase3"}}, false, 0);
        require(b2.applied, "applied edit on reopened draft");

        const auto no_ow = committer.commit_draft(reopened.draft_id, "", false);
        require(!no_ow.committed && no_ow.errors.front().code == "OVERWRITE_REQUIRED",
                "overwrite=false blocked overwriting existing file");

        const auto ok_ow = committer.commit_draft(reopened.draft_id, "", true);
        require(ok_ow.committed, "overwrite=true committed cleanly");

        std::error_code ec;
        std::filesystem::remove_all(ws, ec);
    } catch (...) {
        std::error_code ec;
        std::filesystem::remove_all(ws, ec);
        throw;
    }
}

} // namespace

int main()
{
    try {
        test_sha256_vectors();
        test_lossless_edits_and_reference_safe_renames();
        test_contract_c_wasm_abi();
        test_native_sandbox_drafts_and_recovery();
        std::cout << "Authoring Pure/Native, lossless reference-safe operations, and Contract C WASM ABI passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
