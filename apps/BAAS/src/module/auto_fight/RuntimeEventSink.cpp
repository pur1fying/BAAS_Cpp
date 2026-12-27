#include "module/auto_fight/RuntimeEventSink.h"

#include <chrono>
#include <iostream>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::int64_t current_epoch_ms() noexcept
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

std::string sanitize_text(const std::string& value)
{
    if (BAASTextUtil::validate_utf8(value).ok) {
        return value;
    }
    return BAASTextUtil::sanitize_utf8(value);
}

void sanitize_json_strings(nlohmann::json& root)
{
    std::vector<nlohmann::json*> stack;
    stack.push_back(&root);
    while (!stack.empty()) {
        nlohmann::json* current = stack.back();
        stack.pop_back();
        if (current->is_string()) {
            std::string& text = current->get_ref<std::string&>();
            if (!BAASTextUtil::validate_utf8(text).ok) {
                text = BAASTextUtil::sanitize_utf8(text);
            }
        } else if (current->is_array()) {
            for (auto& item : *current) {
                stack.push_back(&item);
            }
        } else if (current->is_object()) {
            for (auto& [key, item] : current->items()) {
                (void)key;
                stack.push_back(&item);
            }
        }
    }
}

} // namespace

RuntimeEventSink::RuntimeEventSink(
        Passkey,
        std::ostream* raw_stream,
        std::unique_ptr<std::ofstream> owned_file,
        EventCallback callback,
        std::string workflow_id,
        std::string resource_identity,
        std::string run_id
)
    : stream_(raw_stream),
      owned_file_(std::move(owned_file)),
      callback_(std::move(callback)),
      workflow_id_(sanitize_text(workflow_id)),
      resource_identity_(sanitize_text(resource_identity)),
      run_id_(sanitize_text(run_id))
{
}

std::shared_ptr<RuntimeEventSink> RuntimeEventSink::to_stdout(
        std::string workflow_id,
        std::string resource_identity,
        std::string run_id
)
{
    return std::make_shared<RuntimeEventSink>(
            Passkey{},
            &std::cout,
            nullptr,
            nullptr,
            std::move(workflow_id),
            std::move(resource_identity),
            std::move(run_id)
    );
}

std::shared_ptr<RuntimeEventSink> RuntimeEventSink::to_file(
        const std::filesystem::path& path,
        std::string workflow_id,
        std::string resource_identity,
        std::string run_id
)
{
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }
    auto file = std::make_unique<std::ofstream>(path, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!file->is_open()) {
        throw PathError(
                "Failed to open event stream output file: " + BAASTextUtil::path_to_utf8(path)
        );
    }
    std::ostream* raw = file.get();
    return std::make_shared<RuntimeEventSink>(
            Passkey{},
            raw,
            std::move(file),
            nullptr,
            std::move(workflow_id),
            std::move(resource_identity),
            std::move(run_id)
    );
}

std::shared_ptr<RuntimeEventSink> RuntimeEventSink::to_callback(
        EventCallback callback,
        std::string workflow_id,
        std::string resource_identity,
        std::string run_id
)
{
    return std::make_shared<RuntimeEventSink>(
            Passkey{},
            nullptr,
            nullptr,
            std::move(callback),
            std::move(workflow_id),
            std::move(resource_identity),
            std::move(run_id)
    );
}

void RuntimeEventSink::set_workflow_identity(
        const std::string& workflow_id,
        const std::string& resource_identity
)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (workflow_id_.empty() && !workflow_id.empty()) {
        workflow_id_ = sanitize_text(workflow_id);
    }
    if (resource_identity_.empty() && !resource_identity.empty()) {
        resource_identity_ = sanitize_text(resource_identity);
    }
}

void RuntimeEventSink::emit_run_started(const std::string& state_id)
{
    emit("run-started", {{"state_id", state_id}});
}

void RuntimeEventSink::emit_state_entered(const std::string& state_id)
{
    emit("state-entered", {{"state_id", state_id}});
}

void RuntimeEventSink::emit_action_started(
        const std::string& state_id,
        const std::string& action_id
)
{
    emit("action-started", {{"state_id", state_id}, {"action_id", action_id}});
}

void RuntimeEventSink::emit_action_completed(
        const std::string& state_id,
        const std::string& action_id,
        bool success
)
{
    emit("action-completed", {{"state_id", state_id}, {"action_id", action_id}, {"success", success}});
}

void RuntimeEventSink::emit_transition_selected(
        const std::string& from_state,
        const std::string& to_state,
        const std::string& transition_kind,
        std::optional<std::size_t> transition_index
)
{
    nlohmann::json payload = {
        {"from", from_state},
        {"to", to_state},
        {"transition_kind", transition_kind},
        {"transition_index", transition_index.has_value()
                ? nlohmann::json(*transition_index)
                : nlohmann::json(nullptr)},
    };
    emit("transition-selected", std::move(payload));
}

void RuntimeEventSink::emit_run_completed(const std::string& state_id)
{
    emit("run-completed", {{"state_id", state_id}});
}

void RuntimeEventSink::emit_run_cancelled(
        const std::string& state_id,
        const std::string& reason
)
{
    emit("run-cancelled", {{"state_id", state_id}, {"reason", reason}});
}

void RuntimeEventSink::emit_missing_yolo(const std::string& message)
{
    emit("run-failed", {{"message", message}, {"error_code", "MISSING_ASSET"}, {"asset_id", "yolo-models"}});
}

void RuntimeEventSink::emit_run_failed(
        const std::string& state_id,
        const std::string& message
)
{
    emit("run-failed", {{"state_id", state_id}, {"message", message}});
}

void RuntimeEventSink::emit(const std::string& kind, nlohmann::json payload)
{
    sanitize_json_strings(payload);
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json event = {
        {"protocol_version", PROTOCOL_VERSION},
        {"workflow_id", workflow_id_},
        {"resource_identity", resource_identity_},
        {"run_id", run_id_},
        {"seq", ++seq_},
        {"ts_ms", current_epoch_ms()},
        {"kind", sanitize_text(kind)},
    };
    for (auto& [key, val] : payload.items()) {
        event[key] = std::move(val);
    }
    if (stream_ != nullptr) {
        (*stream_) << event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        stream_->flush();
    }
    if (callback_) {
        callback_(event);
    }
}

BAAS_NAMESPACE_END
