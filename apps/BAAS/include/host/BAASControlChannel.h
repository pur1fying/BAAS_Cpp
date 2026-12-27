#ifndef BAAS_CPP_HOST_BAASCONTROLCHANNEL_H_
#define BAAS_CPP_HOST_BAASCONTROLCHANNEL_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "core_defines.h"
#include "host/BAASBattleControlToken.h"
#include "host/BAASIFrameCodec.h"

BAAS_NAMESPACE_BEGIN

enum class BAASControlTransportMode : std::uint8_t {
    INHERITED_HANDLES = 0,
    GUARDED_STDIO = 1,
    LEGACY_V1_STDIO = 2
};

enum class BAASControlPriority : std::uint8_t {
    P0_RPC_RESPONSE = 0,
    P1_EVENT = 1,
    P2_SNAPSHOT = 2
};

struct BAASControlRpcResult {
    bool ok = true;
    nlohmann::json result = nlohmann::json::object();
    int error_code = -32603;
    std::string error_message;

    [[nodiscard]] static BAASControlRpcResult success(nlohmann::json value = nlohmann::json::object())
    {
        return BAASControlRpcResult{true, std::move(value), 0, {}};
    }

    [[nodiscard]] static BAASControlRpcResult failure(int code, std::string message)
    {
        return BAASControlRpcResult{false, nlohmann::json::object(), code, std::move(message)};
    }
};

using BAASControlRpcHandler = std::function<BAASControlRpcResult(const nlohmann::json& params)>;

struct BAASControlChannelStats {
    std::uint64_t p0_sent = 0;
    std::uint64_t p1_sent = 0;
    std::uint64_t p2_sent = 0;
    std::uint64_t p0_dropped = 0;
    std::uint64_t p1_dropped = 0;
    std::uint64_t p2_coalesced = 0;
    std::uint64_t rpc_received = 0;
    std::uint64_t decode_errors = 0;
};

struct BAASControlChannelConfig {
    BAASControlTransportMode mode = BAASControlTransportMode::INHERITED_HANDLES;
    std::intptr_t in_handle = -1;
    std::intptr_t out_handle = -1;
    bool take_handle_ownership = true;
    bool cancel_on_pipe_eof = false;
    std::string role = "app";
    std::size_t max_p0_queue = 256;
    std::size_t max_p1_queue = 2048;
    std::shared_ptr<BAASBattleControlToken> control_token;
    std::function<void(const std::string& reason)> on_shutdown_requested;
    std::unique_ptr<BAASIFrameCodec> codec;
};

// Symmetric JSON-RPC 2.0 control & event plane with dedicated blocking reader thread
// and single 3-tier causal priority writer thread.
class BAASControlChannel {
public:
    static constexpr std::string_view PROTOCOL_NAME = "host.control_rpc.v1";

    BAASControlChannel();
    ~BAASControlChannel() noexcept;

    BAASControlChannel(const BAASControlChannel&) = delete;
    BAASControlChannel& operator=(const BAASControlChannel&) = delete;

    // Starts the channel; for INHERITED_HANDLES strips handle inheritability as first OS action.
    void start(BAASControlChannelConfig config);

    // Interrupts blocking reader immediately and optionally drains queued P0/P1 outbound frames.
    void stop(bool drain_outbound = true) noexcept;

    [[nodiscard]] bool is_running() const noexcept;

    [[nodiscard]] BAASControlTransportMode transport_mode() const noexcept;

    // Register a custom JSON-RPC method (e.g. "fight.pause", "ocr.status").
    void register_method(std::string method, BAASControlRpcHandler handler);

    // Enqueue a JSON-RPC 2.0 notification (non-blocking from hot threads).
    bool send_notification(
            const std::string& method,
            const nlohmann::json& params,
            BAASControlPriority priority = BAASControlPriority::P1_EVENT
    );

    // Enqueue a raw JSON payload (used by LEGACY_V1_STDIO or raw NDJSON consumers).
    bool send_raw_json(
            const nlohmann::json& payload,
            BAASControlPriority priority = BAASControlPriority::P1_EVENT
    );

    [[nodiscard]] BAASControlChannelStats stats() const noexcept;

    // Returns current native read/write handle values (for diagnostics/testing).
    [[nodiscard]] std::intptr_t native_in_handle() const noexcept;
    [[nodiscard]] std::intptr_t native_out_handle() const noexcept;

    [[nodiscard]] static std::string_view transport_mode_name(
            BAASControlTransportMode mode
    ) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASCONTROLCHANNEL_H_
