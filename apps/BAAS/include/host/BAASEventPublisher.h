#ifndef BAAS_CPP_HOST_BAASEVENTPUBLISHER_H_
#define BAAS_CPP_HOST_BAASEVENTPUBLISHER_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "core_defines.h"
#include "host/BAASControlChannel.h"

BAAS_NAMESPACE_BEGIN

struct BAASEventIdentity {
    std::string workflow_id;
    std::string resource_identity;
    std::string run_id;
    int protocol_version = 1;
};

// Monotonic seq envelope publisher for P1 causal runtime events and P2 coalescing snapshots.
// Sanitizes ill-formed UTF-8 so terminal events never drop on ACP or malformed strings.
class BAASEventPublisher {
public:
    using EventCallback = std::function<void(const nlohmann::json&, BAASControlPriority)>;

    [[nodiscard]] static std::shared_ptr<BAASEventPublisher> to_control_channel(
            std::shared_ptr<BAASControlChannel> channel,
            BAASEventIdentity identity = {}
    );

    [[nodiscard]] static std::shared_ptr<BAASEventPublisher> to_stdout(
            BAASEventIdentity identity = {}
    );

    [[nodiscard]] static std::shared_ptr<BAASEventPublisher> to_file(
            const std::filesystem::path& path,
            BAASEventIdentity identity = {}
    );

    [[nodiscard]] static std::shared_ptr<BAASEventPublisher> to_callback(
            EventCallback callback,
            BAASEventIdentity identity = {}
    );

    ~BAASEventPublisher() = default;

    BAASEventPublisher(const BAASEventPublisher&) = delete;
    BAASEventPublisher& operator=(const BAASEventPublisher&) = delete;

    void set_workflow_identity(
            const std::string& workflow_id,
            const std::string& resource_identity
    );

    [[nodiscard]] std::uint64_t last_seq() const noexcept;

    void emit_run_started(const std::string& state_id);

    void emit_state_entered(const std::string& state_id);

    void emit_action_started(
            const std::string& state_id,
            const std::string& action_id
    );

    void emit_action_completed(
            const std::string& state_id,
            const std::string& action_id,
            bool success
    );

    void emit_transition_selected(
            const std::string& from_state,
            const std::string& to_state,
            const std::string& transition_kind,
            std::optional<std::size_t> transition_index
    );

    void emit_run_paused(const std::string& state_id);

    void emit_run_resumed(const std::string& state_id);

    void emit_run_cancelled(
            const std::string& state_id,
            const std::string& reason
    );

    void emit_run_completed(const std::string& state_id);

    void emit_missing_yolo(const std::string& message);

    void emit_run_failed(
            const std::string& state_id,
            const std::string& message
    );

    void emit_custom_event(
            const std::string& kind,
            nlohmann::json payload = nlohmann::json::object()
    );

    // Publishes a coalescing P2 battle snapshot (never blocks hot threads).
    void publish_battle_snapshot(nlohmann::json snapshot_payload);

private:
    struct Passkey {};

public:
    BAASEventPublisher(
            Passkey,
            EventCallback sink,
            BAASEventIdentity identity
    );

private:
    void emit_p1(
            const std::string& kind,
            nlohmann::json payload
    );

    mutable std::mutex mutex_;
    EventCallback sink_;
    BAASEventIdentity identity_;
    std::uint64_t seq_ = 0;
    std::uint64_t snapshot_seq_ = 0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASEVENTPUBLISHER_H_
