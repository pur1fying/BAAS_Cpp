#include "module/auto_fight/authoring/PathPolicy.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

BAAS_NAMESPACE_BEGIN

namespace {

WorkflowErrors make_path_error(const std::string& code, const std::string& message)
{
    WorkflowErrors err;
    err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
    err.code = code;
    err.rule_id = "authoring.path_policy";
    err.path = "/relative_path";
    err.message = message;
    return err;
}

bool is_reparse_or_symlink(const std::filesystem::path& p) noexcept
{
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (!ec && std::filesystem::is_symlink(st)) {
        return true;
    }
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return true;
    }
#endif
    return false;
}

std::string to_lower_ascii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool path_component_equal(const std::filesystem::path& a, const std::filesystem::path& b)
{
#ifdef _WIN32
    const auto& ws_a = a.native();
    const auto& ws_b = b.native();
    if (ws_a.size() != ws_b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < ws_a.size(); ++i) {
        if (std::towlower(ws_a[i]) != std::towlower(ws_b[i])) {
            return false;
        }
    }
    return true;
#else
    return a == b;
#endif
}

bool is_contained_in_root(
        const std::filesystem::path& root,
        const std::filesystem::path& candidate
)
{
    auto r_it = root.begin();
    auto c_it = candidate.begin();
    for (; r_it != root.end(); ++r_it, ++c_it) {
        if (c_it == candidate.end() || !path_component_equal(*r_it, *c_it)) {
            return false;
        }
    }
    return true;
}

} // namespace

PathPolicy::PathPolicy(std::filesystem::path canonical_root)
    : canonical_root_(std::move(canonical_root))
{
}

std::optional<PathPolicy> PathPolicy::from_workspace_root(
        const std::filesystem::path& workspace_root,
        std::string& out_error
)
{
    if (workspace_root.empty()) {
        out_error = "Workspace root path must not be empty.";
        return std::nullopt;
    }
    std::error_code ec;
    if (!std::filesystem::exists(workspace_root, ec) || !std::filesystem::is_directory(workspace_root, ec)) {
        out_error = "Workspace root directory does not exist: " + workspace_root.string();
        return std::nullopt;
    }
    const std::filesystem::path canon = std::filesystem::canonical(workspace_root, ec);
    if (ec || canon.empty()) {
        out_error = "Failed to canonicalize workspace root: " + workspace_root.string();
        return std::nullopt;
    }
    return PathPolicy(canon);
}

bool PathPolicy::resolve_json_path(
        const std::string& relative_path,
        ResolvedWorkspacePath& out_resolved,
        WorkflowErrors& out_error
) const
{
    if (relative_path.empty()) {
        out_error = make_path_error("INVALID_RELATIVE_PATH", "Relative workflow path must not be empty.");
        return false;
    }
    for (const unsigned char byte : relative_path) {
        if (byte < 0x20u || byte == 0x7fu) {
            out_error = make_path_error("INVALID_PATH_CHARACTER", "Path contains control characters.");
            return false;
        }
    }

    if (relative_path.rfind("\\\\", 0) == 0 || relative_path.rfind("//", 0) == 0) {
        out_error = make_path_error("UNC_PATH_REJECTED", "UNC or device paths are rejected.");
        return false;
    }
    if (relative_path.front() == '/' || relative_path.front() == '\\') {
        out_error = make_path_error("ABSOLUTE_PATH_REJECTED", "Absolute paths are rejected.");
        return false;
    }
    if (relative_path.size() >= 2 &&
        std::isalpha(static_cast<unsigned char>(relative_path[0])) && relative_path[1] == ':') {
        out_error = make_path_error("ABSOLUTE_PATH_REJECTED", "Drive-qualified paths are rejected.");
        return false;
    }
    if (relative_path.find(':') != std::string::npos) {
        out_error = make_path_error("ALTERNATE_DATA_STREAM_REJECTED", "Colon characters in paths are rejected.");
        return false;
    }

    std::string normalized = relative_path;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');

    std::vector<std::string> segments;
    std::size_t start = 0;
    while (start <= normalized.size()) {
        const std::size_t slash = normalized.find('/', start);
        const std::string seg = normalized.substr(
                start, slash == std::string::npos ? normalized.size() - start : slash - start);
        if (seg.empty() || seg == ".") {
            out_error = make_path_error("AMBIGUOUS_PATH_REJECTED", "Empty or '.' path segments are rejected.");
            return false;
        }
        if (seg == "..") {
            out_error = make_path_error("PARENT_TRAVERSAL_REJECTED", "Parent directory '..' traversal is rejected.");
            return false;
        }
        if (seg.back() == '.' || seg.back() == ' ') {
            out_error = make_path_error("AMBIGUOUS_PATH_REJECTED", "Trailing dot or space in path segment is rejected.");
            return false;
        }
        if (seg == ".baas_authoring_recovery") {
            out_error = make_path_error("RESERVED_PATH_REJECTED", "Internal recovery directory cannot be targeted.");
            return false;
        }
#ifdef _WIN32
        const std::string lower_seg = to_lower_ascii(seg);
        const std::size_t dot_pos = lower_seg.find('.');
        const std::string base = lower_seg.substr(0, dot_pos);
        const bool numbered_dev = base.size() == 4 &&
                (base.substr(0, 3) == "com" || base.substr(0, 3) == "lpt") &&
                base[3] >= '1' && base[3] <= '9';
        if (base == "con" || base == "prn" || base == "aux" || base == "nul" ||
            base == "conin$" || base == "conout$" || base == "clock$" || numbered_dev) {
            out_error = make_path_error("DEVICE_PATH_REJECTED", "Windows device file names are rejected.");
            return false;
        }
#endif
        segments.push_back(seg);
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }

    const std::string leaf_lower = to_lower_ascii(segments.back());
    if (leaf_lower.size() < 6 || leaf_lower.substr(leaf_lower.size() - 5) != ".json") {
        out_error = make_path_error("DISALLOWED_EXTENSION", "Only '.json' workflow files are permitted.");
        return false;
    }

    std::filesystem::path current = canonical_root_;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const std::u8string u8_seg(segments[i].begin(), segments[i].end());
        current /= std::filesystem::path(u8_seg);
        std::error_code ec;
        const bool seg_exists = std::filesystem::exists(std::filesystem::symlink_status(current, ec));
        if (seg_exists || is_reparse_or_symlink(current)) {
            if (is_reparse_or_symlink(current)) {
                out_error = make_path_error("SYMLINK_ESCAPE_REJECTED", "Symlinks and reparse points inside workspace are rejected.");
                return false;
            }
            if (i + 1 < segments.size() && !std::filesystem::is_directory(current, ec)) {
                out_error = make_path_error("NOT_A_DIRECTORY", "Intermediate path component is not a directory.");
                return false;
            }
            if (i + 1 == segments.size() && std::filesystem::exists(current, ec) &&
                !std::filesystem::is_regular_file(current, ec)) {
                out_error = make_path_error("NOT_A_REGULAR_FILE", "Target path exists and is not a regular file.");
                return false;
            }
        }
    }

    std::error_code wc_ec;
    const std::filesystem::path weak = std::filesystem::weakly_canonical(current, wc_ec);
    if (wc_ec || !is_contained_in_root(canonical_root_, weak)) {
        out_error = make_path_error("PARENT_TRAVERSAL_REJECTED", "Resolved path escapes configured workspace root.");
        return false;
    }

    std::error_code ex_ec;
    out_resolved.canonical_root = canonical_root_;
    out_resolved.target_path = current;
    out_resolved.normalized_relative = normalized;
    out_resolved.exists = std::filesystem::is_regular_file(current, ex_ec);
    return true;
}

std::vector<std::string> PathPolicy::list_workspace_json_files() const
{
    std::vector<std::string> files;
    std::error_code ec;
    auto it = std::filesystem::recursive_directory_iterator(
            canonical_root_, std::filesystem::directory_options::none, ec);
    const auto end = std::filesystem::recursive_directory_iterator();
    while (!ec && it != end) {
        const auto& entry_path = it->path();
        if (is_reparse_or_symlink(entry_path)) {
            if (it->is_directory(ec)) {
                it.disable_recursion_pending();
            }
            it.increment(ec);
            continue;
        }
        const auto fname_u8 = entry_path.filename().u8string();
        const std::string fname(fname_u8.begin(), fname_u8.end());
        if (!fname.empty() && fname[0] == '.') {
            if (it->is_directory(ec)) {
                it.disable_recursion_pending();
            }
            it.increment(ec);
            continue;
        }
        if (it->is_regular_file(ec)) {
            const std::string lower = to_lower_ascii(fname);
            if (lower.size() >= 6 && lower.substr(lower.size() - 5) == ".json") {
                const auto rel_u8 = std::filesystem::relative(entry_path, canonical_root_, ec).generic_u8string();
                if (!ec) {
                    files.emplace_back(rel_u8.begin(), rel_u8.end());
                }
            }
        }
        it.increment(ec);
    }
    std::sort(files.begin(), files.end());
    return files;
}

BAAS_NAMESPACE_END
