#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_RUNTIMEEVENTSINK_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_RUNTIMEEVENTSINK_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>

#include <nlohmann/json.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

// Thread-safe NDJSON emitter for Contract A auto-fight runtime state events.
class RuntimeEventSink {
public:
    using EventCallback = std::function<void(const nlohmann::json&)>;

    static constexpr int PROTOCOL_VERSION = 1;

    static std::shared_ptr<RuntimeEventSink> to_stdout(
            std::string workflow_id,
            std::string resource_identity,
            std::string run_id
    );

    static std::shared_ptr<RuntimeEventSink> to_file(
            const std::filesystem::path& path,
            std::string workflow_id,
            std::string resource_identity,
            std::string run_id
    );

    static std::shared_ptr<RuntimeEventSink> to_callback(
            EventCallback callback,
            std::string workflow_id,
            std::string resource_identity,
            std::string run_id
    );

    ~RuntimeEventSink() = default;

    RuntimeEventSink(const RuntimeEventSink&) = delete;
    RuntimeEventSink& operator=(const RuntimeEventSink&) = delete;

    void set_workflow_identity(
            const std::string& workflow_id,
            const std::string& resource_identity
    );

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

    void emit_run_completed(const std::string& state_id);

    void emit_run_cancelled(
            const std::string& state_id,
            const std::string& reason
    );

    void emit_missing_yolo(const std::string& message);

    void emit_run_failed(
            const std::string& state_id,
            const std::string& message
    );

private:
    struct Passkey {};

public:
    RuntimeEventSink(
            Passkey,
            std::ostream* raw_stream,
            std::unique_ptr<std::ofstream> owned_file,
            EventCallback callback,
            std::string workflow_id,
            std::string resource_identity,
            std::string run_id
    );

private:
    void emit(const std::string& kind, nlohmann::json payload);

    std::mutex mutex_;
    std::ostream* stream_ = nullptr;
    std::unique_ptr<std::ofstream> owned_file_;
    EventCallback callback_;
    std::string workflow_id_;
    std::string resource_identity_;
    std::string run_id_;
    std::uint64_t seq_ = 0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_RUNTIMEEVENTSINK_H_
