#include "host/BAASEventPublisher.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <utility>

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

void sanitize_json_strings(nlohmann::json& value)
{
    if (value.is_string()) {
        std::string& s = value.get_ref<std::string&>();
        if (!BAASTextUtil::validate_utf8(s).ok) {
            s = BAASTextUtil::sanitize_utf8(s);
        }
        return;
    }
    if (value.is_array()) {
        for (auto& item : value) {
            sanitize_json_strings(item);
        }
        return;
    }
    if (value.is_object()) {
        for (auto& [key, item] : value.items()) {
            (void)key;
            sanitize_json_strings(item);
        }
    }
}

std::string dump_ndjson_line(const nlohmann::json& event)
{
    return event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace

BAASEventPublisher::BAASEventPublisher(
        Passkey,
        EventCallback sink,
        BAASEventIdentity identity
)
    : sink_(std::move(sink)),
      identity_(std::move(identity))
{
    identity_.workflow_id = sanitize_text(identity_.workflow_id);
    identity_.resource_identity = sanitize_text(identity_.resource_identity);
    identity_.run_id = sanitize_text(identity_.run_id);
}

std::shared_ptr<BAASEventPublisher> BAASEventPublisher::to_control_channel(
        std::shared_ptr<BAASControlChannel> channel,
        BAASEventIdentity identity
)
{
    if (!channel) {
        throw ValueError("BAASEventPublisher::to_control_channel requires a non-null channel");
    }
    EventCallback sink = [ch = std::move(channel)](
                                 const nlohmann::json& envelope,
                                 BAASControlPriority priority
                         ) {
        if (ch->transport_mode() == BAASControlTransportMode::LEGACY_V1_STDIO) {
            (void)ch->send_raw_json(envelope, priority);
            return;
        }
        const std::string method =
                priority == BAASControlPriority::P2_SNAPSHOT ? "battle.snapshot" : "event";
        (void)ch->send_notification(method, envelope, priority);
    };
    return std::make_shared<BAASEventPublisher>(Passkey{}, std::move(sink), std::move(identity));
}

std::shared_ptr<BAASEventPublisher> BAASEventPublisher::to_stdout(BAASEventIdentity identity)
{
    EventCallback sink = [](const nlohmann::json& envelope, BAASControlPriority) {
        std::cout << dump_ndjson_line(envelope) << '\n';
        std::cout.flush();
    };
    return std::make_shared<BAASEventPublisher>(Passkey{}, std::move(sink), std::move(identity));
}

std::shared_ptr<BAASEventPublisher> BAASEventPublisher::to_file(
        const std::filesystem::path& path,
        BAASEventIdentity identity
)
{
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }
    auto file = std::make_shared<std::ofstream>(
            path,
            std::ios::out | std::ios::trunc | std::ios::binary
    );
    if (!file->is_open()) {
        throw PathError(
                "Failed to open event stream output file: " + BAASTextUtil::path_to_utf8(path)
        );
    }
    EventCallback sink = [out = std::move(file)](const nlohmann::json& envelope, BAASControlPriority) {
        (*out) << dump_ndjson_line(envelope) << '\n';
        out->flush();
    };
    return std::make_shared<BAASEventPublisher>(Passkey{}, std::move(sink), std::move(identity));
}

std::shared_ptr<BAASEventPublisher> BAASEventPublisher::to_callback(
        EventCallback callback,
        BAASEventIdentity identity
)
{
    return std::make_shared<BAASEventPublisher>(
            Passkey{},
            std::move(callback),
            std::move(identity)
    );
}

void BAASEventPublisher::set_workflow_identity(
        const std::string& workflow_id,
        const std::string& resource_identity
)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (identity_.workflow_id.empty() && !workflow_id.empty()) {
        identity_.workflow_id = sanitize_text(workflow_id);
    }
    if (identity_.resource_identity.empty() && !resource_identity.empty()) {
        identity_.resource_identity = sanitize_text(resource_identity);
    }
}

std::uint64_t BAASEventPublisher::last_seq() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return seq_;
}

void BAASEventPublisher::emit_run_started(const std::string& state_id)
{
    emit_p1("run-started", {{"state_id", sanitize_text(state_id)}});
}

void BAASEventPublisher::emit_state_entered(const std::string& state_id)
{
    emit_p1("state-entered", {{"state_id", sanitize_text(state_id)}});
}

void BAASEventPublisher::emit_action_started(
        const std::string& state_id,
        const std::string& action_id
)
{
    emit_p1(
            "action-started",
            {{"state_id", sanitize_text(state_id)}, {"action_id", sanitize_text(action_id)}}
    );
}

void BAASEventPublisher::emit_action_completed(
        const std::string& state_id,
        const std::string& action_id,
        bool success
)
{
    emit_p1(
            "action-completed",
            {
                    {"state_id", sanitize_text(state_id)},
                    {"action_id", sanitize_text(action_id)},
                    {"success", success}
            }
    );
}

void BAASEventPublisher::emit_transition_selected(
        const std::string& from_state,
        const std::string& to_state,
        const std::string& transition_kind,
        std::optional<std::size_t> transition_index
)
{
    nlohmann::json payload = {
            {"from", sanitize_text(from_state)},
            {"to", sanitize_text(to_state)},
            {"transition_kind", sanitize_text(transition_kind)},
            {"transition_index",
             transition_index.has_value() ? nlohmann::json(*transition_index)
                                          : nlohmann::json(nullptr)}
    };
    emit_p1("transition-selected", std::move(payload));
}

void BAASEventPublisher::emit_run_paused(const std::string& state_id)
{
    emit_p1("run-paused", {{"state_id", sanitize_text(state_id)}});
}

void BAASEventPublisher::emit_run_resumed(const std::string& state_id)
{
    emit_p1("run-resumed", {{"state_id", sanitize_text(state_id)}});
}

void BAASEventPublisher::emit_run_cancelled(
        const std::string& state_id,
        const std::string& reason
)
{
    emit_p1(
            "run-cancelled",
            {{"state_id", sanitize_text(state_id)}, {"reason", sanitize_text(reason)}}
    );
}

void BAASEventPublisher::emit_run_completed(const std::string& state_id)
{
    emit_p1("run-completed", {{"state_id", sanitize_text(state_id)}});
}

void BAASEventPublisher::emit_missing_yolo(const std::string& message)
{
    emit_p1(
            "run-failed",
            {
                    {"message", sanitize_text(message)},
                    {"error_code", "MISSING_ASSET"},
                    {"asset_id", "yolo-models"}
            }
    );
}

void BAASEventPublisher::emit_run_failed(
        const std::string& state_id,
        const std::string& message
)
{
    emit_p1(
            "run-failed",
            {{"state_id", sanitize_text(state_id)}, {"message", sanitize_text(message)}}
    );
}

void BAASEventPublisher::emit_custom_event(
        const std::string& kind,
        nlohmann::json payload
)
{
    emit_p1(sanitize_text(kind), std::move(payload));
}

void BAASEventPublisher::publish_battle_snapshot(nlohmann::json snapshot_payload)
{
    sanitize_json_strings(snapshot_payload);
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json envelope = {
            {"protocol_version", identity_.protocol_version},
            {"workflow_id", identity_.workflow_id},
            {"resource_identity", identity_.resource_identity},
            {"run_id", identity_.run_id},
            {"snapshot_seq", ++snapshot_seq_},
            {"ts_ms", current_epoch_ms()},
            {"kind", "battle-snapshot"}
    };
    if (snapshot_payload.is_object()) {
        for (auto& [key, val] : snapshot_payload.items()) {
            envelope[key] = std::move(val);
        }
    } else {
        envelope["payload"] = std::move(snapshot_payload);
    }
    if (sink_) {
        sink_(envelope, BAASControlPriority::P2_SNAPSHOT);
    }
}

void BAASEventPublisher::emit_p1(
        const std::string& kind,
        nlohmann::json payload
)
{
    sanitize_json_strings(payload);
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json envelope = {
            {"protocol_version", identity_.protocol_version},
            {"workflow_id", identity_.workflow_id},
            {"resource_identity", identity_.resource_identity},
            {"run_id", identity_.run_id},
            {"seq", ++seq_},
            {"ts_ms", current_epoch_ms()},
            {"kind", kind}
    };
    if (payload.is_object()) {
        for (auto& [key, val] : payload.items()) {
            envelope[key] = std::move(val);
        }
    }
    if (sink_) {
        sink_(envelope, BAASControlPriority::P1_EVENT);
    }
}

BAAS_NAMESPACE_END
