#include "module/auto_fight/mcp/McpServer.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "BAASLocalHttp.h"
#include "RuntimePaths.h"
#include "cli/HostConfigBuilders.h"
#include "host/BAASAppHost.h"
#include "host/BAASControlChannel.h"
#include "host/BAASProcessControl.h"
#include "host/BAASRuntimeInstanceLock.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

#include "module/auto_fight/authoring/AtomicFile.h"
#include "module/auto_fight/authoring/AuthoringService.h"
#include "module/auto_fight/authoring/EditableWorkflow.h"
#include "module/auto_fight/authoring/OperationCodec.h"
#include "module/auto_fight/workflow/AuthoringHash.h"
#include "module/auto_fight/workflow/RuleCatalog.h"
#include "module/auto_fight/workflow/SchemaService.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("mcp.server");

// A stalled diagnostics consumer must not prevent RPC replies or supervised shutdown.
class McpDiagnostics {
public:
#ifdef _WIN32
    McpDiagnostics()
    {
        add_redact_secret(raw_ipc_token_from_environment());
        if (GetFileType(output_) != FILE_TYPE_PIPE) {
            return;
        }
        // Switching to PIPE_NOWAIT can fail with ERROR_PIPE_BUSY once a frame is queued.
        // Set the mode once, before the handshake, and restore it when the session ends.
        if (!GetNamedPipeHandleStateW(output_, &mode_, nullptr, nullptr, nullptr, nullptr, 0)) {
            disabled_ = true;
        } else if (!(mode_ & PIPE_NOWAIT)) {
            DWORD nonblocking = mode_ | PIPE_NOWAIT;
            restore_ = SetNamedPipeHandleState(output_, &nonblocking, nullptr, nullptr) != FALSE;
            disabled_ = !restore_;
        }
    }

    ~McpDiagnostics()
    {
        if (restore_) {
            SetNamedPipeHandleState(output_, &mode_, nullptr, nullptr);
        }
    }
#else
    McpDiagnostics()
    {
        add_redact_secret(raw_ipc_token_from_environment());
        // Both CLI entry points own this process. A closed pipe is a failed write.
        std::signal(SIGPIPE, SIG_IGN);
    }
#endif

    void add_redact_secret(const std::string& secret)
    {
        if (secret.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(writer_);
        if (std::find(secrets_.begin(), secrets_.end(), secret) == secrets_.end()) {
            secrets_.push_back(secret);
        }
    }

    bool try_write(const std::string& message)
    {
        if (message.empty()) {
            return false;
        }
        std::unique_lock lock(writer_, std::try_to_lock);
        if (!lock || disabled_) {
            return false;
        }
        const std::string scrubbed = redact_locked(message);
        return write_raw_locked(scrubbed);
    }

    // Redact secrets strictly inside JSON string values BEFORE serialization so tokens such as ":"
    // or "\"" can never corrupt JSON structure.
    bool try_write_json(const std::string& json_message)
    {
        if (json_message.empty()) {
            return false;
        }
        std::unique_lock lock(writer_, std::try_to_lock);
        if (!lock || disabled_) {
            return false;
        }
        if (secrets_.empty()) {
            return write_raw_locked(json_message);
        }
        try {
            nlohmann::ordered_json doc = nlohmann::ordered_json::parse(json_message);
            std::vector<nlohmann::ordered_json*> stack;
            stack.push_back(&doc);
            while (!stack.empty()) {
                nlohmann::ordered_json* cur = stack.back();
                stack.pop_back();
                if (cur->is_string()) {
                    std::string& val = cur->get_ref<std::string&>();
                    val = redact_locked(val);
                } else if (cur->is_array()) {
                    for (auto& item : *cur) {
                        stack.push_back(&item);
                    }
                } else if (cur->is_object()) {
                    for (auto& [k, item] : cur->items()) {
                        (void)k;
                        stack.push_back(&item);
                    }
                }
            }
            return write_raw_locked(
                    doc.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
            );
        } catch (...) {
            return write_raw_locked(redact_locked(json_message));
        }
    }

private:
    bool write_raw_locked(const std::string& payload)
    {
        if (payload.empty() || payload.size() >= 4096) {
            return false;
        }
        const auto line = payload + '\n';
#ifdef _WIN32
        DWORD written = 0;
        const bool ok = WriteFile(output_, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        const bool complete = ok && written == line.size();
#else
        const auto limit = fpathconf(STDERR_FILENO, _PC_PIPE_BUF);
        if (limit <= 0 || line.size() > static_cast<std::size_t>(limit)) {
            return false;
        }
        const int flags = fcntl(STDERR_FILENO, F_GETFL);
        if (flags == -1) {
            return false;
        }
        const bool restore = (flags & O_NONBLOCK) == 0;
        if (restore && fcntl(STDERR_FILENO, F_SETFL, flags | O_NONBLOCK) == -1) {
            return false;
        }
        const auto written = write(STDERR_FILENO, line.data(), line.size());
        if (restore && fcntl(STDERR_FILENO, F_SETFL, flags) == -1) {
            disabled_ = true;
        }
        const bool complete = written == static_cast<ssize_t>(line.size());
#endif
        // Do not turn a short write into a malformed record by appending another event.
        if (!complete && written > 0) {
            disabled_ = true;
        }
        return complete;
    }
    std::string redact_locked(const std::string& input) const
    {
        if (secrets_.empty()) {
            return input;
        }
        std::size_t pos = 0;
        std::string out;
        bool matched_any = false;
        while (pos < input.size()) {
            std::size_t best_pos = std::string::npos;
            std::size_t best_len = 0;
            for (const std::string& secret : secrets_) {
                const std::size_t found = input.find(secret, pos);
                if (found != std::string::npos &&
                    (found < best_pos || (found == best_pos && secret.size() > best_len))) {
                    best_pos = found;
                    best_len = secret.size();
                }
            }
            if (best_pos == std::string::npos) {
                if (!matched_any) {
                    return input;
                }
                out.append(input.data() + pos, input.size() - pos);
                break;
            }
            if (!matched_any) {
                out.reserve(input.size());
                matched_any = true;
            }
            if (best_pos > pos) {
                out.append(input.data() + pos, best_pos - pos);
            }
            out.append("[REDACTED]");
            pos = best_pos + best_len;
        }
        return out;
    }

    std::mutex writer_;
    bool disabled_ = false;
    std::vector<std::string> secrets_;
#ifdef _WIN32
    HANDLE output_ = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode_ = 0;
    bool restore_ = false;
#endif
};

using OrderedJson = nlohmann::ordered_json;

// Cancelable blocking line reader for MCP stdio transport (interruptible on parent exit or signal).
class McpStdioLineReader {
public:
    explicit McpStdioLineReader(const std::shared_ptr<BAASBattleControlToken>& token)
        : state_(std::make_shared<State>())
    {
#ifdef _WIN32
        state_->in_handle = GetStdHandle(STD_INPUT_HANDLE);
        (void)DuplicateHandle(
                GetCurrentProcess(),
                GetCurrentThread(),
                GetCurrentProcess(),
                &state_->reader_thread,
                0,
                FALSE,
                DUPLICATE_SAME_ACCESS
        );
#else
        int fds[2] = {-1, -1};
        if (::pipe(fds) == 0) {
            (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
            (void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
            (void)::fcntl(fds[1], F_SETFL, O_NONBLOCK);
            state_->wake_read_fd = fds[0];
            state_->wake_write_fd = fds[1];
        }
#endif
        if (token) {
            auto st = state_;
            token->on_cancel([st]() {
                st->cancelled.store(true, std::memory_order_seq_cst);
#ifdef _WIN32
                int fast_yields = 0;
                for (;;) {
                    if (!st->in_blocking_read.load(std::memory_order_seq_cst)) {
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(st->mutex);
                        if (!st->active || !st->in_blocking_read.load(std::memory_order_seq_cst)) {
                            return;
                        }
                        if (st->in_handle != nullptr && st->in_handle != INVALID_HANDLE_VALUE) {
                            (void)CancelIoEx(st->in_handle, nullptr);
                        }
                        if (st->reader_thread != nullptr && st->reader_thread != INVALID_HANDLE_VALUE) {
                            (void)CancelSynchronousIo(st->reader_thread);
                        }
                    }
                    if (fast_yields < 32) {
                        ++fast_yields;
                        SwitchToThread();
                        continue;
                    }
                    std::unique_lock<std::mutex> lock(st->mutex);
                    st->cv.wait_for(
                            lock,
                            std::chrono::milliseconds(1),
                            [&]() {
                                return !st->active ||
                                       !st->in_blocking_read.load(std::memory_order_seq_cst);
                            }
                    );
                }
#else
                std::lock_guard<std::mutex> lock(st->mutex);
                if (!st->active) {
                    return;
                }
                if (st->wake_write_fd >= 0) {
                    const char b = 1;
                    const ssize_t ignored = ::write(st->wake_write_fd, &b, 1);
                    (void)ignored;
                }
#endif
            });
        }
    }

    ~McpStdioLineReader() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->active = false;
#ifdef _WIN32
            if (state_->reader_thread != nullptr && state_->reader_thread != INVALID_HANDLE_VALUE) {
                CloseHandle(state_->reader_thread);
                state_->reader_thread = nullptr;
            }
#else
            if (state_->wake_read_fd >= 0) {
                ::close(state_->wake_read_fd);
                state_->wake_read_fd = -1;
            }
            if (state_->wake_write_fd >= 0) {
                ::close(state_->wake_write_fd);
                state_->wake_write_fd = -1;
            }
#endif
        }
        state_->cv.notify_all();
    }

    bool next_line(std::string& line)
    {
        constexpr std::size_t kMaxBufferBytes = 32U * 1024U * 1024U;
        std::array<char, 4096> chunk{};
        while (!state_->cancelled.load(std::memory_order_acquire)) {
            const std::size_t nl = buffered_.find('\n');
            if (nl != std::string::npos || eof_) {
                if (buffered_.empty()) {
                    return false;
                }
                line = buffered_.substr(0, nl);
                buffered_.erase(0, nl == std::string::npos ? nl : nl + 1U);
                return true;
            }
#ifdef _WIN32
            if (state_->in_handle == nullptr || state_->in_handle == INVALID_HANDLE_VALUE) {
                return false;
            }
            struct ScopedReadGuard {
                State& state;
                explicit ScopedReadGuard(State& s) noexcept : state(s)
                {
                    state.in_blocking_read.store(true, std::memory_order_seq_cst);
                }
                ~ScopedReadGuard() noexcept
                {
                    state.in_blocking_read.store(false, std::memory_order_seq_cst);
                    {
                        std::lock_guard<std::mutex> lock(state.mutex);
                    }
                    state.cv.notify_all();
                }
            };
            DWORD got = 0;
            bool read_ok = false;
            {
                ScopedReadGuard read_guard(*state_);
                if (state_->cancelled.load(std::memory_order_seq_cst)) {
                    return false;
                }
                read_ok = ReadFile(
                        state_->in_handle,
                        chunk.data(),
                        static_cast<DWORD>(chunk.size()),
                        &got,
                        nullptr
                ) != FALSE;
            }
            if (!read_ok) {
                if (state_->cancelled.load(std::memory_order_acquire)) {
                    return false;
                }
                eof_ = true;
                continue;
            }
            if (got == 0) {
                eof_ = true;
                continue;
            }
            buffered_.append(chunk.data(), static_cast<std::size_t>(got));
#else
            std::array<pollfd, 2> fds{{
                    {STDIN_FILENO, POLLIN, 0},
                    {state_->wake_read_fd, POLLIN, 0}
            }};
            const int ready = ::poll(fds.data(), state_->wake_read_fd >= 0 ? 2 : 1, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (state_->cancelled.load(std::memory_order_acquire) ||
                (state_->wake_read_fd >= 0 && (fds[1].revents & (POLLIN | POLLERR | POLLHUP)))) {
                return false;
            }
            if (fds[0].revents & (POLLERR | POLLNVAL)) {
                eof_ = true;
                continue;
            }
            if (fds[0].revents & (POLLIN | POLLHUP)) {
                const ssize_t got = ::read(STDIN_FILENO, chunk.data(), chunk.size());
                if (got < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return false;
                }
                if (got == 0) {
                    eof_ = true;
                    continue;
                }
                buffered_.append(chunk.data(), static_cast<std::size_t>(got));
            }
#endif
            if (buffered_.size() > kMaxBufferBytes) {
                return false;
            }
        }
        return false;
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<bool> cancelled{false};
        std::atomic<bool> in_blocking_read{false};
        bool active = true;
#ifdef _WIN32
        HANDLE in_handle = INVALID_HANDLE_VALUE;
        HANDLE reader_thread = nullptr;
#else
        int wake_read_fd = -1;
        int wake_write_fd = -1;
#endif
    };

    std::shared_ptr<State> state_;
    std::string buffered_;
    bool eof_ = false;
};

OrderedJson jsonrpc_result(const nlohmann::json& id, OrderedJson result)
{
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", std::move(result)},
    };
}

OrderedJson jsonrpc_error(const nlohmann::json& id, int code, const std::string& message)
{
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"error", {
            {"code", code},
            {"message", message},
        }},
    };
}

OrderedJson wrap_tool_result(OrderedJson payload, bool is_error)
{
    const std::string text = payload.dump();
    return {
        {"content", OrderedJson::array({
            {
                {"type", "text"},
                {"text", text},
            }
        })},
        {"structuredContent", std::move(payload)},
        {"isError", is_error},
    };
}

std::string str_arg(const OrderedJson& args, const std::string& key, const std::string& def = "")
{
    const auto it = args.find(key);
    if (it != args.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return def;
}

bool bool_arg(const OrderedJson& args, const std::string& key, bool def = false)
{
    const auto it = args.find(key);
    if (it != args.end() && it->is_boolean()) {
        return it->get<bool>();
    }
    return def;
}

OrderedJson build_mcp_tools_catalog()
{
    return OrderedJson::array({
        {
            {"name", "get_contract_info"},
            {"description", "Return BAAS_Cpp commit, resource_identity, workspace root, server/language profiles, and supported typed operations."},
            {"inputSchema", {{"type", "object"}, {"properties", OrderedJson::object()}}},
        },
        {
            {"name", "list_workflows"},
            {"description", "List all .json workflow files inside the configured workspace root."},
            {"inputSchema", {{"type", "object"}, {"properties", OrderedJson::object()}}},
        },
        {
            {"name", "read_workflow"},
            {"description", "Read and validate a workflow file inside the workspace root."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "validate_workflow"},
            {"description", "Validate a workspace file or inline raw_json against BAAS_Cpp Workflow Core."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"raw_json", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"error_mode", {{"type", "string"}, {"enum", {"all", "first"}}}},
                }},
            }},
        },
        {
            {"name", "get_contextual_schema"},
            {"description", "Return contextual JSON Schema grounded in live draft/file context and embedded resources."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"target", {{"type", "string"}}},
                    {"relative_path", {{"type", "string"}}},
                    {"draft_id", {{"type", "string"}}},
                    {"raw_json", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"partial_input", {{"type", "object"}}},
                }},
            }},
        },
        {
            {"name", "list_rules"},
            {"description", "List authoritative BAAS_Cpp workflow and authoring validation rules."},
            {"inputSchema", {{"type", "object"}, {"properties", OrderedJson::object()}}},
        },
        {
            {"name", "describe_rule"},
            {"description", "Describe a specific validation rule by rule_id."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"rule_id"}},
                {"properties", {{"rule_id", {{"type", "string"}}}}},
            }},
        },
        {
            {"name", "analyze_compatibility"},
            {"description", "Perform read-only compatibility analysis against server/language and resource_identity (never auto-migrates)."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"raw_json", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"expected_resource_identity", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "create_workflow"},
            {"description", "Create a new minimal valid workflow file in the workspace (explicit overwrite required if file exists)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"start_state", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                }},
            }},
        },
        {
            {"name", "open_draft"},
            {"description", "Open an existing workspace workflow into an atomic revision-tracked draft."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "apply_draft_operations"},
            {"description", "Apply an atomic batch of typed domain operations to an open draft (validation failure leaves revision unchanged)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"draft_id", "operations"}},
                {"properties", {
                    {"draft_id", {{"type", "string"}}},
                    {"operations", {{"type", "array"}}},
                    {"preview_only", {{"type", "boolean"}}},
                    {"expected_revision", {{"type", "integer"}}},
                }},
            }},
        },
        {
            {"name", "commit_draft"},
            {"description", "Atomically commit an open valid draft to disk within the workspace."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"draft_id"}},
                {"properties", {
                    {"draft_id", {{"type", "string"}}},
                    {"target_relative_path", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                    {"expected_source_sha256", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "apply_file_operations"},
            {"description", "Atomically apply typed domain operations to a workspace workflow file and save if valid."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path", "operations"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"operations", {{"type", "array"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"expected_sha256", {{"type", "string"}}},
                    {"preview_only", {{"type", "boolean"}}},
                }},
            }},
        },
        {
            {"name", "rename_workflow"},
            {"description", "Atomically rename a workflow file inside the workspace (explicit overwrite required if destination exists)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"source_relative_path", "target_relative_path"}},
                {"properties", {
                    {"source_relative_path", {{"type", "string"}}},
                    {"target_relative_path", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                }},
            }},
        },
        {
            {"name", "delete_workflow"},
            {"description", "Delete an explicit workflow file inside the workspace (requires confirm_delete=true)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path", "confirm_delete"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"confirm_delete", {{"type", "boolean"}}},
                    {"expected_sha256", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "export_workflow"},
            {"description", "Export a validated draft or workspace workflow to an explicit target_relative_path inside the workspace."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"target_relative_path"}},
                {"properties", {
                    {"draft_id", {{"type", "string"}}},
                    {"source_relative_path", {{"type", "string"}}},
                    {"target_relative_path", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                }},
            }},
        },
    });
}

} // namespace

McpWorkspaceSession::McpWorkspaceSession(
        Passkey,
        PathPolicy policy,
        std::string baas_cpp_commit
)
    : path_policy_(std::move(policy)),
      recovery_store_(path_policy_.canonical_root() / ".baas_authoring_recovery"),
      draft_store_(path_policy_, recovery_store_),
      committer_(draft_store_, path_policy_),
      baas_cpp_commit_(std::move(baas_cpp_commit))
{
}

std::unique_ptr<McpWorkspaceSession> McpWorkspaceSession::create(
        const std::filesystem::path& workspace_dir,
        const std::string& baas_cpp_commit,
        std::string& out_error
)
{
    auto policy = PathPolicy::from_workspace_root(workspace_dir, out_error);
    if (!policy.has_value()) {
        return nullptr;
    }
#ifndef _WIN32
    if (!BAASTextUtil::validate_utf8(policy->canonical_root().native()).ok) {
        out_error = "Workspace canonical root path is not valid UTF-8.";
        return nullptr;
    }
#endif
    return std::make_unique<McpWorkspaceSession>(
            Passkey{},
            std::move(*policy),
            baas_cpp_commit
    );
}

void McpWorkspaceSession::enable_workspace_events()
{
    events_enabled_ = true;
}

std::string McpWorkspaceSession::status_json(const std::string& transport, const std::string& url) const
{
    const OrderedJson status = {
        {"running", true}, {"transport", transport}, {"url", url},
        {"workspace", BAASTextUtil::path_to_utf8(path_policy_.canonical_root())},
        {"lease_owner_pid", BAASProcessControl::current_pid()},
        {"active_drafts", draft_store_.open_draft_count()},
        {"last_tool", last_tool_}, {"last_error", nullptr}
    };
    return OrderedJson{{"type", "mcp_status"}, {"status", status}}.dump();
}

void McpWorkspaceSession::report_change(
        const std::string& operation,
        const std::string& relative_path,
        const std::string& hash,
        const std::string& previous_path
)
{
    if (!events_enabled_) {
        return;
    }
    OrderedJson event = {
        {"type", "workspace_changed"}, {"op", operation}, {"relative_path", relative_path}, {"sha256", hash}
    };
    if (!previous_path.empty()) {
        event["source_relative_path"] = previous_path;
    }
    pending_event_ = event.dump();
}

std::string McpWorkspaceSession::take_workspace_event()
{
    return std::exchange(pending_event_, {});
}

std::optional<std::string> McpWorkspaceSession::handle_jsonrpc_line(const std::string& raw_line)
{
    OrderedJson req;
    try {
        req = OrderedJson::parse(raw_line);
    } catch (const std::exception& e) {
        return jsonrpc_error(nullptr, -32700, std::string("Parse error: ") + e.what()).dump();
    }
    if (!req.is_object()) {
        return jsonrpc_error(nullptr, -32600, "Invalid Request: root must be a JSON object.").dump();
    }

    const bool has_id = req.contains("id");
    const nlohmann::json id = has_id ? nlohmann::json(req["id"]) : nlohmann::json(nullptr);
    if (!req.contains("method") || !req["method"].is_string()) {
        if (!has_id) {
            return std::nullopt;
        }
        return jsonrpc_error(id, -32600, "Invalid Request: missing string 'method'.").dump();
    }
    const std::string method = req["method"].get<std::string>();
    const OrderedJson params = (req.contains("params") && req["params"].is_object())
            ? req["params"]
            : OrderedJson::object();

    // JSON-RPC notifications (e.g. notifications/initialized) produce no response frame.
    if (!has_id) {
        return std::nullopt;
    }

    if (method == "ping") {
        return jsonrpc_result(id, OrderedJson::object()).dump();
    }

    if (method == "initialize") {
        std::string proto_ver = str_arg(params, "protocolVersion", "2025-06-18");
        OrderedJson init_res = {
            {"protocolVersion", proto_ver},
            {"capabilities", {
                {"tools", {{"listChanged", false}}},
                {"resources", {{"subscribe", false}, {"listChanged", false}}},
            }},
            {"serverInfo", {
                {"name", "baas-auto-fight-mcp"},
                {"version", "1.0.0"},
                {"baas_cpp_commit", baas_cpp_commit_},
                {"resource_identity", workflow_resources().identity},
            }},
        };
        return jsonrpc_result(id, std::move(init_res)).dump();
    }

    if (method == "server/discover") {
        OrderedJson disc = {
            {"protocol_version", "2026-07-28"},
            {"baas_cpp_commit", baas_cpp_commit_},
            {"resource_identity", workflow_resources().identity},
            {"workspace_root", BAASTextUtil::path_to_utf8(path_policy_.canonical_root())},
            {"methods", {"initialize", "ping", "server/discover", "tools/list", "tools/call", "resources/list", "resources/read"}},
            {"tools", build_mcp_tools_catalog()},
        };
        return jsonrpc_result(id, std::move(disc)).dump();
    }

    if (method == "tools/list") {
        return jsonrpc_result(id, {{"tools", build_mcp_tools_catalog()}}).dump();
    }

    if (method == "resources/list") {
        OrderedJson res_list = OrderedJson::array();
        for (const auto& rel : path_policy_.list_workspace_json_files()) {
            res_list.push_back({
                {"uri", "baas-axis:///" + rel},
                {"name", rel},
                {"mimeType", "application/json"},
            });
        }
        return jsonrpc_result(id, {{"resources", std::move(res_list)}}).dump();
    }

    if (method == "resources/read") {
        const std::string uri = str_arg(params, "uri");
        const std::string prefix = "baas-axis:///";
        if (uri.rfind(prefix, 0) != 0) {
            return jsonrpc_error(id, -32602, "Unsupported resource URI scheme: " + uri).dump();
        }
        const std::string rel = uri.substr(prefix.size());
        ResolvedWorkspacePath resolved;
        WorkflowErrors path_err;
        if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
            return jsonrpc_error(id, -32602, path_err.code + ": " + path_err.message).dump();
        }
        const auto read_res = atomic_read_regular_file(resolved.target_path);
        if (!read_res.ok) {
            return jsonrpc_error(id, -32602, read_res.error_code + ": " + read_res.message).dump();
        }
        OrderedJson contents = OrderedJson::array({
            {
                {"uri", uri},
                {"mimeType", "application/json"},
                {"text", read_res.bytes},
            }
        });
        return jsonrpc_result(id, {{"contents", std::move(contents)}}).dump();
    }

    if (method == "tools/call") {
        const std::string tool_name = str_arg(params, "name");
        if (events_enabled_ && tool_name.size() <= 64 &&
            tool_name.find_first_not_of("abcdefghijklmnopqrstuvwxyz_") == std::string::npos) {
            last_tool_ = tool_name;
        }
        const OrderedJson args = (params.contains("arguments") && params["arguments"].is_object())
                ? params["arguments"]
                : OrderedJson::object();
        const std::string server = str_arg(args, "server", "CN");
        const std::string language = str_arg(args, "language", "zh-cn");

        if (tool_name == "get_contract_info") {
            OrderedJson info = OrderedJson::parse(dispatch_authoring_json_request(
                    OrderedJson{{"op", "get_contract_info"}}.dump(), baas_cpp_commit_));
            info["workspace_root"] = BAASTextUtil::path_to_utf8(path_policy_.canonical_root());
            return jsonrpc_result(id, wrap_tool_result(std::move(info), false)).dump();
        }

        if (tool_name == "list_workflows") {
            OrderedJson items = OrderedJson::array();
            for (const auto& rel : path_policy_.list_workspace_json_files()) {
                ResolvedWorkspacePath resolved;
                WorkflowErrors ignored;
                if (path_policy_.resolve_json_path(rel, resolved, ignored)) {
                    const auto rd = atomic_read_regular_file(resolved.target_path);
                    if (rd.ok) {
                        items.push_back({
                            {"relative_path", rel},
                            {"sha256", rd.sha256},
                            {"size_bytes", rd.bytes.size()},
                        });
                    }
                }
            }
            return jsonrpc_result(id, wrap_tool_result({{"ok", true}, {"workflows", std::move(items)}}, false)).dump();
        }

        if (tool_name == "read_workflow") {
            const std::string rel = str_arg(args, "relative_path");
            ResolvedWorkspacePath resolved;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
            }
            const auto rd = atomic_read_regular_file(resolved.target_path);
            if (!rd.ok) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", rd.error_code}, {"message", rd.message}}}}, true)).dump();
            }
            OrderedJson parsed = OrderedJson::parse(dispatch_authoring_json_request(
                    OrderedJson{
                        {"op", "parse_workflow"},
                        {"raw_json", rd.bytes},
                        {"server", server},
                        {"language", language},
                    }.dump(),
                    baas_cpp_commit_
            ));
            parsed["relative_path"] = resolved.normalized_relative;
            parsed["raw_json"] = rd.bytes;
            return jsonrpc_result(id, wrap_tool_result(std::move(parsed), false)).dump();
        }

        if (tool_name == "validate_workflow" || tool_name == "analyze_compatibility") {
            std::string raw_json = str_arg(args, "raw_json");
            const std::string rel = str_arg(args, "relative_path");
            if (raw_json.empty() && !rel.empty()) {
                ResolvedWorkspacePath resolved;
                WorkflowErrors path_err;
                if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
                }
                const auto rd = atomic_read_regular_file(resolved.target_path);
                if (!rd.ok) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", {{"code", rd.error_code}, {"message", rd.message}}}}, true)).dump();
                }
                raw_json = rd.bytes;
            }
            OrderedJson sub_req = {
                {"op", tool_name == "validate_workflow" ? "parse_workflow" : "analyze_compatibility"},
                {"raw_json", raw_json},
                {"server", server},
                {"language", language},
                {"error_mode", str_arg(args, "error_mode", "all")},
                {"expected_resource_identity", str_arg(args, "expected_resource_identity")},
            };
            OrderedJson out = OrderedJson::parse(dispatch_authoring_json_request(sub_req.dump(), baas_cpp_commit_));
            const bool is_err = !out.value("ok", false);
            return jsonrpc_result(id, wrap_tool_result(std::move(out), is_err)).dump();
        }

        if (tool_name == "get_contextual_schema") {
            std::string raw_json = str_arg(args, "raw_json");
            const std::string draft_id = str_arg(args, "draft_id");
            const std::string rel = str_arg(args, "relative_path");
            if (raw_json.empty() && !draft_id.empty()) {
                const auto snap = draft_store_.get_draft(draft_id);
                if (!snap.has_value()) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", {{"code", "DRAFT_NOT_FOUND"}, {"message", "Unknown draft_id"}}}}, true)).dump();
                }
                raw_json = snap->raw_json;
            } else if (raw_json.empty() && !rel.empty()) {
                ResolvedWorkspacePath resolved;
                WorkflowErrors path_err;
                if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
                }
                const auto rd = atomic_read_regular_file(resolved.target_path);
                if (!rd.ok) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", {{"code", rd.error_code}, {"message", rd.message}}}}, true)).dump();
                }
                raw_json = rd.bytes;
            }
            SchemaQueryOptions query;
            query.target = str_arg(args, "target", "workflow");
            query.server = server;
            query.language = language;
            query.workflow_json = std::move(raw_json);
            if (args.contains("partial_input") && args["partial_input"].is_object()) {
                query.partial_input = args["partial_input"];
            }
            return jsonrpc_result(id, wrap_tool_result({
                {"ok", true},
                {"resource_identity", workflow_resources().identity},
                {"schema", build_contextual_schema(query)},
            }, false)).dump();
        }

        if (tool_name == "list_rules" || tool_name == "describe_rule") {
            OrderedJson sub_req = args;
            sub_req["op"] = tool_name;
            OrderedJson out = OrderedJson::parse(dispatch_authoring_json_request(sub_req.dump(), baas_cpp_commit_));
            const bool is_err = !out.value("ok", false);
            return jsonrpc_result(id, wrap_tool_result(std::move(out), is_err)).dump();
        }

        if (tool_name == "create_workflow") {
            const std::string rel = str_arg(args, "relative_path");
            const std::string start_st = str_arg(args, "start_state", "start");
            const bool overwrite = bool_arg(args, "overwrite", false);

            ResolvedWorkspacePath resolved;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
            }

            const WorkflowParseOptions opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            const EditableWorkflow wf = EditableWorkflow::create_minimal(start_st, opts);
            if (wf.model().has_errors()) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(wf.model().Errors.front())}}, true)).dump();
            }

            const auto wr = atomic_write_regular_file(resolved.target_path, wf.raw_json(), overwrite);
            if (!wr.ok) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", wr.error_code}, {"message", wr.message}}}}, true)).dump();
            }
            report_change(tool_name, resolved.normalized_relative, wr.sha256);
            return jsonrpc_result(id, wrap_tool_result({
                {"ok", true},
                {"relative_path", resolved.normalized_relative},
                {"sha256", wr.sha256},
                {"raw_json", wf.raw_json()},
            }, false)).dump();
        }

        if (tool_name == "open_draft") {
            const std::string rel = str_arg(args, "relative_path");
            DraftSnapshot snap;
            WorkflowErrors err;
            if (!draft_store_.open_from_file(rel, server, language, snap, err)) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(err)}}, true)).dump();
            }
            return jsonrpc_result(id, wrap_tool_result({
                {"ok", true},
                {"draft_id", snap.draft_id},
                {"relative_path", snap.relative_path},
                {"revision", snap.revision},
                {"source_sha256", snap.source_sha256},
                {"draft_sha256", snap.draft_sha256},
                {"commit_eligible", snap.commit_eligible},
            }, false)).dump();
        }

        if (tool_name == "apply_draft_operations") {
            const std::string draft_id = str_arg(args, "draft_id");
            if (!args.contains("operations")) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", "MISSING_OPERATIONS"}, {"message", "Missing 'operations' array."}}}}, true)).dump();
            }
            OperationBatch batch;
            std::vector<WorkflowErrors> dec_errs;
            if (!decode_operation_batch(args["operations"], batch, dec_errs)) {
                OrderedJson errs = OrderedJson::array();
                for (const auto& e : dec_errs) errs.push_back(serialize_workflow_diagnostic(e));
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"applied", false}, {"errors", std::move(errs)}}, true)).dump();
            }
            std::optional<std::uint64_t> expected_rev;
            if (args.contains("expected_revision") && args["expected_revision"].is_number_unsigned()) {
                expected_rev = args["expected_revision"].get<std::uint64_t>();
            }
            const bool preview_only = bool_arg(args, "preview_only", false);
            const auto res = draft_store_.apply_operations(draft_id, batch, preview_only, expected_rev);
            OrderedJson out = serialize_batch_result(res);
            out["draft_id"] = draft_id;
            return jsonrpc_result(id, wrap_tool_result(std::move(out), res.has_errors)).dump();
        }

        if (tool_name == "commit_draft") {
            const std::string draft_id = str_arg(args, "draft_id");
            const std::string target_rel = str_arg(args, "target_relative_path");
            const bool overwrite = bool_arg(args, "overwrite", false);
            const std::string expected_sha = str_arg(args, "expected_source_sha256");

            const auto commit_res = committer_.commit_draft(draft_id, target_rel, overwrite, expected_sha);
            if (!commit_res.committed) {
                OrderedJson errs = OrderedJson::array();
                for (const auto& e : commit_res.errors) errs.push_back(serialize_workflow_diagnostic(e));
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"committed", false}, {"errors", std::move(errs)}}, true)).dump();
            }
            report_change(tool_name, commit_res.relative_path, commit_res.sha256);
            return jsonrpc_result(id, wrap_tool_result({
                {"ok", true},
                {"committed", true},
                {"draft_id", draft_id},
                {"relative_path", commit_res.relative_path},
                {"sha256", commit_res.sha256},
            }, false)).dump();
        }

        if (tool_name == "apply_file_operations") {
            const std::string rel = str_arg(args, "relative_path");
            const std::string expected_sha = str_arg(args, "expected_sha256");
            const bool preview_only = bool_arg(args, "preview_only", false);
            ResolvedWorkspacePath resolved;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
            }
            const auto rd = atomic_read_regular_file(resolved.target_path);
            if (!rd.ok) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", rd.error_code}, {"message", rd.message}}}}, true)).dump();
            }
            if (!expected_sha.empty() && rd.sha256 != expected_sha) {
                return jsonrpc_result(id, wrap_tool_result({
                    {"ok", false},
                    {"applied", false},
                    {"error", {{"code", "REVISION_CONFLICT"}, {"message", "File SHA-256 mismatch."}}},
                }, true)).dump();
            }
            if (!args.contains("operations")) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", "MISSING_OPERATIONS"}, {"message", "Missing 'operations'."}}}}, true)).dump();
            }
            OperationBatch batch;
            std::vector<WorkflowErrors> dec_errs;
            if (!decode_operation_batch(args["operations"], batch, dec_errs)) {
                OrderedJson errs = OrderedJson::array();
                for (const auto& e : dec_errs) errs.push_back(serialize_workflow_diagnostic(e));
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"applied", false}, {"errors", std::move(errs)}}, true)).dump();
            }

            const WorkflowParseOptions opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            std::vector<WorkflowErrors> init_errs;
            auto editable = EditableWorkflow::from_json_bytes(rd.bytes, opts, 0, init_errs);
            if (!editable.has_value()) {
                OrderedJson errs = OrderedJson::array();
                for (const auto& e : init_errs) errs.push_back(serialize_workflow_diagnostic(e));
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"applied", false}, {"errors", std::move(errs)}}, true)).dump();
            }

            const auto exec_res = execute_operation_batch(*editable, batch, preview_only);
            if (exec_res.has_errors) {
                return jsonrpc_result(id, wrap_tool_result(serialize_batch_result(exec_res), true)).dump();
            }
            if (!preview_only) {
                const auto wr = atomic_write_regular_file(resolved.target_path, exec_res.raw_json, true, rd.sha256);
                if (!wr.ok) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"applied", false}, {"error", {{"code", wr.error_code}, {"message", wr.message}}}}, true)).dump();
                }
                report_change(tool_name, resolved.normalized_relative, wr.sha256);
            }
            OrderedJson out = serialize_batch_result(exec_res);
            out["relative_path"] = resolved.normalized_relative;
            return jsonrpc_result(id, wrap_tool_result(std::move(out), false)).dump();
        }

        if (tool_name == "rename_workflow") {
            const std::string src_rel = str_arg(args, "source_relative_path");
            const std::string dst_rel = str_arg(args, "target_relative_path");
            const bool overwrite = bool_arg(args, "overwrite", false);
            ResolvedWorkspacePath src_res;
            ResolvedWorkspacePath dst_res;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(src_rel, src_res, path_err) ||
                !path_policy_.resolve_json_path(dst_rel, dst_res, path_err)) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
            }
            const auto rn = atomic_rename_regular_file(src_res.target_path, dst_res.target_path, overwrite);
            if (!rn.ok) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", rn.error_code}, {"message", rn.message}}}}, true)).dump();
            }
            report_change(tool_name, dst_res.normalized_relative, rn.sha256, src_res.normalized_relative);
            return jsonrpc_result(id, wrap_tool_result({
                {"ok", true},
                {"source_relative_path", src_res.normalized_relative},
                {"target_relative_path", dst_res.normalized_relative},
                {"sha256", rn.sha256},
            }, false)).dump();
        }

        if (tool_name == "delete_workflow") {
            const std::string rel = str_arg(args, "relative_path");
            const bool confirm_del = bool_arg(args, "confirm_delete", false);
            if (!confirm_del) {
                return jsonrpc_result(id, wrap_tool_result({
                    {"ok", false},
                    {"error", {{"code", "CONFIRM_DELETE_REQUIRED"}, {"message", "delete_workflow requires confirm_delete=true."}}},
                }, true)).dump();
            }
            ResolvedWorkspacePath resolved;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
            }
            const auto del = atomic_delete_regular_file(resolved.target_path, str_arg(args, "expected_sha256"));
            if (!del.ok) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", del.error_code}, {"message", del.message}}}}, true)).dump();
            }
            report_change(tool_name, resolved.normalized_relative, del.sha256);
            return jsonrpc_result(id, wrap_tool_result({
                {"ok", true},
                {"deleted", true},
                {"relative_path", resolved.normalized_relative},
                {"deleted_sha256", del.sha256},
            }, false)).dump();
        }

        if (tool_name == "export_workflow") {
            const std::string dst_rel = str_arg(args, "target_relative_path");
            const bool overwrite = bool_arg(args, "overwrite", false);
            ResolvedWorkspacePath dst_res;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(dst_rel, dst_res, path_err)) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
            }

            std::string raw_payload;
            const std::string draft_id = str_arg(args, "draft_id");
            const std::string src_rel = str_arg(args, "source_relative_path");
            if (!draft_id.empty()) {
                const auto snap = draft_store_.get_draft(draft_id);
                if (!snap.has_value()) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", {{"code", "DRAFT_NOT_FOUND"}, {"message", "Unknown draft_id."}}}}, true)).dump();
                }
                raw_payload = snap->raw_json;
            } else if (!src_rel.empty()) {
                ResolvedWorkspacePath src_res;
                if (!path_policy_.resolve_json_path(src_rel, src_res, path_err)) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", serialize_workflow_diagnostic(path_err)}}, true)).dump();
                }
                const auto rd = atomic_read_regular_file(src_res.target_path);
                if (!rd.ok) {
                    return jsonrpc_result(id, wrap_tool_result(
                            {{"ok", false}, {"error", {{"code", rd.error_code}, {"message", rd.message}}}}, true)).dump();
                }
                raw_payload = rd.bytes;
            } else {
                return jsonrpc_result(id, wrap_tool_result({
                    {"ok", false},
                    {"error", {{"code", "MISSING_SOURCE"}, {"message", "Provide draft_id or source_relative_path."}}},
                }, true)).dump();
            }

            const WorkflowParseOptions opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            const WorkflowModel checked = parse_workflow(raw_payload, opts);
            if (checked.has_errors()) {
                OrderedJson errs = OrderedJson::array();
                for (const auto& d : checked.Errors) {
                    if (d.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC) {
                        errs.push_back(serialize_workflow_diagnostic(d));
                    }
                }
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"exported", false}, {"errors", std::move(errs)}}, true)).dump();
            }

            const auto wr = atomic_write_regular_file(dst_res.target_path, raw_payload, overwrite);
            if (!wr.ok) {
                return jsonrpc_result(id, wrap_tool_result(
                        {{"ok", false}, {"error", {{"code", wr.error_code}, {"message", wr.message}}}}, true)).dump();
            }
            report_change(tool_name, dst_res.normalized_relative, wr.sha256);
            return jsonrpc_result(id, wrap_tool_result({
                {"ok", true},
                {"exported", true},
                {"target_relative_path", dst_res.normalized_relative},
                {"sha256", wr.sha256},
                {"resource_identity", workflow_resources().identity},
            }, false)).dump();
        }

        return jsonrpc_error(id, -32601, "Unknown MCP tool: " + tool_name).dump();
    }

    return jsonrpc_error(id, -32601, "Method not found: " + method).dump();
}

int report_mcp_failure(const std::string& message)
{
    // parse_cli can fail before the transport is constructed.
    McpDiagnostics diagnostics;
    diagnostics.try_write(message);
    return 1;
}

int run_auto_fight_mcp_server(
        const BAASMcpOptions& opts,
        const std::string& baas_cpp_commit,
        bool legacy
)
{
    McpDiagnostics diagnostics;
    try {
        std::string token;
        if (opts.transport == "http") {
            token = ipc_token_from_environment();
            diagnostics.add_redact_secret(token);
            if (opts.no_auth &&
                (opts.supervision.parent_pid > 0 || opts.require_auth || !token.empty())) {
                diagnostics.try_write("Conflicting MCP authentication options");
                return 1;
            }
            if (token.empty() &&
                (opts.supervision.parent_pid > 0 || opts.require_auth || (!legacy && !opts.no_auth))) {
                diagnostics.try_write("HTTP MCP requires BAAS_IPC_TOKEN");
                return 1;
            }
        } else if (opts.no_auth || opts.require_auth) {
            diagnostics.try_write("Authentication flags require HTTP");
            return 1;
        }

        std::filesystem::path workspace_dir;
        if (!BAASTextUtil::try_utf8_to_path(opts.workspace, workspace_dir) || workspace_dir.empty()) {
            diagnostics.try_write("Invalid --workspace path");
            return 1;
        }

        std::string session_err;
        auto session = McpWorkspaceSession::create(workspace_dir, baas_cpp_commit, session_err);
        if (session == nullptr) {
            diagnostics.try_write(session_err);
            return 1;
        }

        // McpDiagnostics is the sole stderr writer in MCP mode so MCP_HTTP_LISTENING and
        // JSON diagnostics are never interleaved by BAASNonBlockingStderrSink. Only enable
        // BAASLogSystem in strict FILE_ONLY mode when file logging is requested.
        const bool enable_mcp_file_logging =
                opts.logging.log_mode == "file" ||
                opts.logging.log_mode == "stderr_and_file" ||
                (!opts.logging.log_dir.empty() && opts.logging.log_mode != "null");
        const bool suppress_diagnostics =
                opts.logging.log_mode == "file" || opts.logging.log_mode == "null";

        BAASAppHostConfig host_cfg;
        host_cfg.role = "mcp";
        host_cfg.project_dir = session->path_policy().canonical_root();
        host_cfg.init_winsock = (opts.transport == "http");
        host_cfg.enable_logging = enable_mcp_file_logging;
        if (enable_mcp_file_logging) {
            const std::filesystem::path fallback_log_root = RuntimePaths::resolve_project_dir({});
            BAASLoggingOptions file_log_opts = opts.logging;
            file_log_opts.log_mode = "file";
            host_cfg.log_config = baas_make_log_config(
                    file_log_opts,
                    fallback_log_root,
                    "mcp",
                    {},
                    token.empty() ? std::vector<std::string>{} : std::vector<std::string>{token}
            );
        }
        host_cfg.enable_crash_report = true;
        host_cfg.enable_instance_lock = true;
        host_cfg.instance_lock_file = baas_runtime_lock_path(
                session->path_policy().canonical_root(),
                "mcp"
        );
        host_cfg.instance_lock_options = BAASRuntimeLockOptions{
            .expected_role = "mcp",
            .expected_event = "ready"
        };
        host_cfg.enable_process_control = true;
        host_cfg.process_control_config.parent_pid = opts.supervision.parent_pid;
        host_cfg.enable_control_channel =
                (opts.transport == "http") ||
                (opts.control.control_mode == "inherited_handles");
        if (host_cfg.enable_control_channel) {
            host_cfg.control_channel_config = baas_make_control_channel_config(opts.control, "mcp");
        }

        BAASAppHost host(std::move(host_cfg));

        const std::string workspace_utf8 =
                BAASTextUtil::path_to_utf8(session->path_policy().canonical_root());
        if (!legacy) {
            session->enable_workspace_events();
        }
        if (opts.transport == "stdio") {
#ifdef _WIN32
            (void)_setmode(_fileno(stdin), _O_BINARY);
            (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
            BAAS_LOG_INFO(kLog, "mcp.started", "transport", "stdio", "workspace", workspace_utf8);
            if (!legacy && !suppress_diagnostics) {
                diagnostics.try_write_json(session->status_json("stdio", ""));
            }
            McpStdioLineReader reader(host.control_token());
            std::string line;
            while (reader.next_line(line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.empty()) {
                    continue;
                }
                const auto resp = session->handle_jsonrpc_line(line);
                const std::string event = session->take_workspace_event();
                if (!event.empty()) {
                    BAAS_LOG_INFO(kLog, "mcp.workspace_changed", "event", event);
                    if (!suppress_diagnostics) {
                        diagnostics.try_write_json(event);
                    }
                }
                if (resp.has_value()) {
                    std::cout << *resp << '\n';
                    if (!std::cout.flush()) {
                        // The peer cannot receive responses. Do not execute buffered mutations.
                        return 1;
                    }
                }
            }
            BAAS_LOG_INFO(kLog, "mcp.stopped", "transport", "stdio");
            return 0;
        }

        int bound_port = opts.port;
        httplib::Server svr;
        std::mutex session_mutex;
        std::string endpoint;

        svr.Get("/healthz", [&](const httplib::Request& req, httplib::Response& res) {
            if (!local_http_request(req, bound_port)) {
                res.status = 403;
                return;
            }
            res.set_content("{\"ok\":true}", "application/json; charset=utf-8");
        });

        if (!legacy && !token.empty()) {
            svr.Get("/status", [&](const httplib::Request& req, httplib::Response& res) {
                if (!local_http_request(req, bound_port)) {
                    res.status = 403;
                    return;
                }
                if (!authenticated_request(req, token)) {
                    res.status = 401;
                    return;
                }
                std::lock_guard lock(session_mutex);
                res.set_content(session->status_json("http", endpoint), "application/json");
            });
        }

        svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
            if (!local_http_request(req, bound_port)) {
                res.status = 403;
                return;
            }
            if (!authenticated_request(req, token)) {
                res.status = 401;
                return;
            }
            if (req.body.size() > MAX_WORKFLOW_FILE_BYTES * 2) {
                res.status = 413;
                res.set_content("{\"error\":\"Payload too large\"}", "application/json; charset=utf-8");
                return;
            }

            std::optional<std::string> reply;
            std::string event;
            {
                std::lock_guard<std::mutex> lock(session_mutex);
                reply = session->handle_jsonrpc_line(req.body);
                event = session->take_workspace_event();
            }
            if (!event.empty()) {
                BAAS_LOG_INFO(kLog, "mcp.workspace_changed", "event", event);
                if (!suppress_diagnostics) {
                    diagnostics.try_write_json(event);
                }
            }
            if (!reply.has_value()) {
                res.status = 202;
                return;
            }
            res.status = 200;
            res.set_content(*reply, "application/json; charset=utf-8");
        });

        const std::string bind_host = opts.host == "localhost" ? "127.0.0.1" :
                                      opts.host == "[::1]" ? "::1" : opts.host;
        if (opts.port == 0) {
            bound_port = svr.bind_to_any_port(bind_host);
            if (bound_port <= 0) {
                diagnostics.try_write("Failed to bind loopback MCP HTTP server on " + bind_host);
                return 1;
            }
        } else {
            if (!svr.bind_to_port(bind_host, opts.port)) {
                diagnostics.try_write(
                        "Failed to bind loopback MCP HTTP server on " + bind_host + ":" +
                        std::to_string(opts.port)
                );
                return 1;
            }
        }

        const auto display_host = bind_host == "::1" ? "[::1]" : bind_host;
        endpoint = "http://" + display_host + ":" + std::to_string(bound_port) + "/mcp";
        // Serialize the workspace before announcing a usable HTTP endpoint.
        const std::string startup = legacy ? std::string{} : session->status_json("http", endpoint);

        bool supervised = false;
        std::jthread watcher([&](std::stop_token cancelled) {
            try {
                svr.wait_until_ready();
                if (!svr.is_running()) {
                    return;
                }
                // Ephemeral ports (--port 0) must announce MCP_HTTP_LISTENING so the host can
                // discover the bound port; fixed ports honor --log-mode file/null suppression.
                const bool emit_listening = (!suppress_diagnostics) || (opts.port == 0);
                if (emit_listening && !diagnostics.try_write("MCP_HTTP_LISTENING " + endpoint) &&
                    opts.port == 0) {
                    svr.stop();
                    return;
                }
                BAAS_LOG_INFO(
                        kLog,
                        "mcp.started",
                        "transport",
                        "http",
                        "endpoint",
                        endpoint,
                        "workspace",
                        workspace_utf8
                );
                if (!suppress_diagnostics) {
                    diagnostics.try_write_json(startup);
                }

                const auto control_token = host.control_token();
                const std::stop_callback stop_cb(cancelled, [control_token]() {
                    control_token->request_cancel("server_exit");
                });
                control_token->wait_until_cancelled();
                if (!cancelled.stop_requested()) {
                    supervised = true;
                }
            } catch (...) {
                // An unmonitored endpoint must not survive its controller.
            }
            if (!cancelled.stop_requested()) {
                svr.stop();
            }
        });
        const bool ok = svr.listen_after_bind();
        svr.decommission();
        watcher.request_stop();
        watcher.join();
        BAAS_LOG_INFO(kLog, "mcp.stopped", "transport", "http");
        return ok && supervised ? 0 : 1;
    } catch (const std::exception& error) {
        diagnostics.try_write(error.what());
        return 1;
    } catch (...) {
        diagnostics.try_write("Unhandled MCP server failure");
        return 1;
    }
}

BAAS_NAMESPACE_END
