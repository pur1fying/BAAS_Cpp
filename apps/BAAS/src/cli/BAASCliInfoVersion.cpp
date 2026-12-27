#include "cli/BAASCliInfoVersion.h"

#include <array>
#include <cstdint>
#include <fstream>
#include <system_error>
#include <utility>
#include <vector>

#if __has_include("BAAS_version.h")
#include "BAAS_version.h"
#endif

#ifndef BAAS_VERSION
#define BAAS_VERSION "0.0.0-dev"
#endif
#ifndef GIT_HASH
#define GIT_HASH "unknown"
#endif
#ifndef BAAS_PLATFORM_ID
#define BAAS_PLATFORM_ID "unknown"
#endif
#ifndef BAAS_ORT_PACKAGE_VERSION
#define BAAS_ORT_PACKAGE_VERSION "unknown"
#endif

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 2> kVersionAliases = {"--version", "-V"};
constexpr std::array<BAASCliOptionSpec, 1> kVersionOptions = {kBAASOptJson};
constexpr BAASCliCommandSpec kVersionCommandSpec = {
    .id = "version", .name = "version", .full_path = "version",
    .summary = "Show release version and build identity",
    .description = "Display BAAS_APP release version metadata (legacy aliases: --version, -V).",
    .aliases = kVersionAliases, .options = kVersionOptions, .cli_error_exit_code = 2
};

constexpr std::array<BAASCliOptionSpec, 2> kInfoOptions = {kBAASOptJson, kBAASOptProjectDir};
constexpr BAASCliCommandSpec kInfoCommandSpec = {
    .id = "info", .name = "info", .full_path = "info",
    .summary = "Inspect runtime identity, capabilities, and installed resources",
    .description = "Query BAAS_APP build identity, protocol capabilities, compiled features, and local assets.",
    .options = kInfoOptions, .cli_error_exit_code = 2
};

void append_json_escaped(std::string& out, std::string_view text)
{
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (const char ch : text) {
        const auto c = static_cast<std::uint8_t>(ch);
        switch (ch) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20u) {
                    out.append("\\u00").push_back(kHex[(c >> 4u) & 0x0Fu]);
                    out.push_back(kHex[c & 0x0Fu]);
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    out.push_back('"');
}

nlohmann::json detect_installed_ocr_languages(const std::filesystem::path& project_dir)
{
    nlohmann::json languages = nlohmann::json::array();
    if (project_dir.empty()) {
        return languages;
    }
    const std::filesystem::path resource_dir = project_dir / "resource";
    const std::filesystem::path ocr_dir = resource_dir / "ocr_models";
    std::ifstream config(resource_dir / "static.json", std::ios::binary);
    if (!config.is_open()) {
        return languages;
    }
    const nlohmann::json data = nlohmann::json::parse(config, nullptr, false);
    if (data.is_discarded() || !data.is_object() || !data.contains("ocr_model_name") ||
        !data.at("ocr_model_name").is_object()) {
        return languages;
    }

    // Deduplicate filesystem stat calls across languages sharing PP-OCRv6 files (17 -> 7).
    std::vector<std::pair<std::string, bool>> cache;
    cache.reserve(16);
    auto exists_cached = [&](const std::string& rel_utf8) -> bool {
        for (const auto& [name, ok] : cache) {
            if (name == rel_utf8) {
                return ok;
            }
        }
        std::filesystem::path rel_path;
        std::error_code ec;
        const bool ok = !rel_utf8.empty() && baas_cli_try_utf8_to_path(rel_utf8, rel_path) &&
                        std::filesystem::is_regular_file(ocr_dir / rel_path, ec);
        cache.emplace_back(rel_utf8, ok);
        return ok;
    };

    for (const auto& [lang, model] : data.at("ocr_model_name").items()) {
        if (!model.is_object()) {
            continue;
        }
        bool installed = true;
        for (const std::string_view key : {"det", "rec", "dict"}) {
            const auto it = model.find(std::string(key));
            if (it == model.end()) {
                if (key == "det") {
                    continue;
                }
                installed = false;
                break;
            }
            if (!it->is_string()) {
                installed = false;
                break;
            }
            const std::string& file = it->get_ref<const std::string&>();
            if (file.empty() && key == "det") {
                continue;
            }
            if (!exists_cached(file)) {
                installed = false;
                break;
            }
        }
        if (installed) {
            languages.push_back(lang);
        }
    }
    return languages;
}

} // namespace

bool baas_compiled_feature_cuda() noexcept
{
#if defined(BAAS_CLI_HAS_CUDA) && BAAS_CLI_HAS_CUDA
    return true;
#else
    return false;
#endif
}

bool baas_compiled_feature_scrcpy() noexcept
{
#if defined(BAAS_CLI_HAS_SCRCPY) && BAAS_CLI_HAS_SCRCPY
    return true;
#else
    return false;
#endif
}

const BAASCliCommandSpec& baas_version_command_spec() noexcept { return kVersionCommandSpec; }
const BAASCliCommandSpec& baas_info_command_spec() noexcept { return kInfoCommandSpec; }

BAASVersionIdentity baas_default_version_identity()
{
    return {BAAS_VERSION, GIT_HASH, BAAS_PLATFORM_ID, BAAS_ORT_PACKAGE_VERSION};
}

BAASInfoRuntimeContext baas_default_info_context()
{
    return {
        .version = BAAS_VERSION,
        .release_version = std::string("v") + BAAS_VERSION,
        .commit = GIT_HASH,
        .platform = BAAS_PLATFORM_ID,
        .ort_package_version = BAAS_ORT_PACKAGE_VERSION,
        .has_cuda = baas_compiled_feature_cuda(),
        .has_scrcpy = baas_compiled_feature_scrcpy()
    };
}

bool baas_bind_version_options(const BAASCliParseResult& parsed, BAASVersionOptions& out, std::string& error)
{
    if (!parsed.ok() || parsed.command_id != "version") {
        error = "Parse result does not target the version command";
        return false;
    }
    out = {{parsed.flag_value("--json")}};
    return true;
}

std::string baas_format_version_output(const BAASVersionOptions& options, const BAASVersionIdentity& id)
{
    if (!options.output.json) {
        return id.version + "\n";
    }
    // Manual RFC 8259 JSON serialization eliminates nlohmann::json heap churn on version --json.
    std::string out;
    out.reserve(192 + id.version.size() * 2 + id.commit.size() + id.platform.size() + id.ort_package_version.size());
    out.append("{\"commit\":");
    append_json_escaped(out, id.commit);
    out.append(",\"ort_package_version\":");
    append_json_escaped(out, id.ort_package_version);
    out.append(",\"platform\":");
    append_json_escaped(out, id.platform);
    out.append(",\"release_version\":");
    append_json_escaped(out, "v" + id.version);
    out.append(",\"schema_version\":1,\"version\":");
    append_json_escaped(out, id.version);
    out.append("}\n");
    return out;
}

int baas_run_version_command(const BAASVersionOptions& options, std::ostream& out, const BAASVersionIdentity& id)
{
    out << baas_format_version_output(options, id);
    return 0;
}

bool baas_bind_info_options(const BAASCliParseResult& parsed, BAASInfoOptions& out, std::string& error)
{
    if (!parsed.ok() || parsed.command_id != "info") {
        error = "Parse result does not target the info command";
        return false;
    }
    out = {{parsed.flag_value("--json")}, {parsed.string_value("--project-dir")}};
    return true;
}

nlohmann::json baas_build_info_json(const BAASInfoOptions& options, const BAASInfoRuntimeContext& ctx)
{
    bool invalid_dir = false;
    std::filesystem::path root = ctx.resolved_project_dir;
    if (root.empty()) {
        std::filesystem::path explicit_dir;
        if (!options.project.project_dir.empty() &&
            !baas_cli_try_utf8_to_path(options.project.project_dir, explicit_dir)) {
            invalid_dir = true;
        }
        if (!invalid_dir) {
            root = baas_cli_resolve_project_dir(explicit_dir);
        }
    }

    nlohmann::json capabilities = nlohmann::json::array();
    for (const std::string_view cap : baas_cli_collect_capabilities()) {
        capabilities.push_back(std::string(cap));
    }
    nlohmann::json commands = nlohmann::json::array();
    for (const std::string_view cmd : baas_cli_collect_leaf_command_paths()) {
        commands.push_back(std::string(cmd));
    }

    std::error_code ec;
    const bool yolo_present = !invalid_dir && !root.empty() &&
                              std::filesystem::is_regular_file(root / "resource" / "yolo_models" / "best.onnx", ec);

    return nlohmann::json{
        {"schema_version", 1}, {"protocol_version", 1},
        {"version", ctx.version}, {"release_version", ctx.release_version},
        {"commit", ctx.commit}, {"resource_identity", ctx.resource_identity},
        {"platform", ctx.platform}, {"ort_version", ctx.ort_version},
        {"ort_package_version", ctx.ort_package_version},
        {"project_dir", invalid_dir ? std::string{} : baas_cli_path_to_utf8(root)},
        {"compiled_features", {
            {"cuda", ctx.has_cuda}, {"scrcpy", ctx.has_scrcpy},
            {"ocr_server", ctx.has_ocr_server}, {"auto_fight", ctx.has_auto_fight}, {"mcp", ctx.has_mcp}
        }},
        {"capabilities", std::move(capabilities)},
        {"commands", std::move(commands)},
        {"assets", {{"yolo_models_present", yolo_present}}},
        {"ocr_languages", invalid_dir ? nlohmann::json::array() : detect_installed_ocr_languages(root)}
    };
}

std::string baas_format_info_output(const BAASInfoOptions& options, const BAASInfoRuntimeContext& ctx)
{
    return baas_build_info_json(options, ctx).dump(options.output.json ? -1 : 2) + "\n";
}

int baas_run_info_command(const BAASInfoOptions& options, std::ostream& out, const BAASInfoRuntimeContext& ctx)
{
    out << baas_format_info_output(options, ctx);
    return 0;
}

BAAS_NAMESPACE_END
