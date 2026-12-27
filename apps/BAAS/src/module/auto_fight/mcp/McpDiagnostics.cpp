#include "McpInternal.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "BAASLocalHttp.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("mcp.diagnostics");

} // namespace

struct McpDiagnostics::PlatformState {
#ifdef _WIN32
    HANDLE output = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    bool restore = false;
#endif
};

McpDiagnostics::McpDiagnostics()
    : platform_(std::make_unique<PlatformState>())
{
    add_redact_secret(raw_ipc_token_from_environment());
#ifdef _WIN32
    if (GetFileType(platform_->output) != FILE_TYPE_PIPE) {
        return;
    }
    // Switching to PIPE_NOWAIT can fail with ERROR_PIPE_BUSY once a frame is queued.
    // Set the mode once, before the handshake, and restore it when the session ends.
    if (!GetNamedPipeHandleStateW(platform_->output, &platform_->mode, nullptr, nullptr, nullptr, nullptr, 0)) {
        disabled_ = true;
    } else if (!(platform_->mode & PIPE_NOWAIT)) {
        DWORD nonblocking = platform_->mode | PIPE_NOWAIT;
        platform_->restore =
                SetNamedPipeHandleState(platform_->output, &nonblocking, nullptr, nullptr) != FALSE;
        disabled_ = !platform_->restore;
    }
#else
    // Both CLI entry points own this process. A closed pipe is a failed write.
    std::signal(SIGPIPE, SIG_IGN);
#endif
}

McpDiagnostics::~McpDiagnostics() noexcept
{
#ifdef _WIN32
    if (platform_ != nullptr && platform_->restore) {
        SetNamedPipeHandleState(platform_->output, &platform_->mode, nullptr, nullptr);
    }
#endif
}

void McpDiagnostics::add_redact_secret(const std::string& secret)
{
    if (secret.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(writer_);
    if (std::find(secrets_.begin(), secrets_.end(), secret) == secrets_.end()) {
        secrets_.push_back(secret);
    }
}

bool McpDiagnostics::try_write(const std::string& message)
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

bool McpDiagnostics::try_write_json(const std::string& json_message)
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

void McpDiagnostics::emit_workspace_event(
        const std::string& event,
        bool suppress_diagnostics
)
{
    if (event.empty()) {
        return;
    }
    BAAS_LOG_INFO(kLog, "mcp.workspace_changed", "event", event);
    if (!suppress_diagnostics) {
        try_write_json(event);
    }
}

bool McpDiagnostics::write_raw_locked(const std::string& payload)
{
    if (payload.empty() || payload.size() >= 4096) {
        return false;
    }
    const auto line = payload + '\n';
#ifdef _WIN32
    DWORD written = 0;
    const auto expected = static_cast<DWORD>(line.size());
    const bool ok = WriteFile(platform_->output, line.data(), expected, &written, nullptr) != FALSE;
    const bool complete = ok && written == expected;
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

std::string McpDiagnostics::redact_locked(const std::string& input) const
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

int report_mcp_failure(const std::string& message)
{
    // parse_cli can fail before the transport is constructed.
    McpDiagnostics diagnostics;
    diagnostics.try_write(message);
    return 1;
}

BAAS_NAMESPACE_END
