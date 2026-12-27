#ifndef BAAS_CPP_HOST_BAASBATTLECONTROLTOKEN_H_
#define BAAS_CPP_HOST_BAASBATTLECONTROLTOKEN_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "BAASExceptions.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

// Cancellation error inheriting HumanTakeOverError so legacy action handlers never swallow stops.
class BAASRunCancelledError : public HumanTakeOverError {
public:
    explicit BAASRunCancelledError(const std::string& msg = "Run cancelled")
        : HumanTakeOverError(msg)
    {
    }
};

// Narrow thread-safe control token shared across AppHost, ProcessControl, ControlChannel, and runtime.
class BAASBattleControlToken {
public:
    BAASBattleControlToken() = default;
    ~BAASBattleControlToken() = default;

    BAASBattleControlToken(const BAASBattleControlToken&) = delete;
    BAASBattleControlToken& operator=(const BAASBattleControlToken&) = delete;

    void request_cancel(const std::string& reason = "cancelled");

    [[nodiscard]] bool is_cancelled() const noexcept
    {
        return cancelled_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::string cancel_reason() const;

    void throw_if_cancelled() const;

    // Blocks until cancellation is requested.
    void wait_until_cancelled() const;

    // Blocks up to timeout until cancelled. Returns true if cancelled.
    [[nodiscard]] bool wait_until_cancelled_for(std::chrono::milliseconds timeout) const;

    void request_pause() noexcept;

    void resume() noexcept;

    [[nodiscard]] bool is_paused() const noexcept
    {
        return paused_.load(std::memory_order_acquire);
    }

    // Blocks while paused until either resumed or cancelled. Returns false if cancelled.
    [[nodiscard]] bool wait_while_paused() const;

    // Blocks while paused up to timeout. Returns true if unpaused and not cancelled.
    [[nodiscard]] bool wait_while_paused_for(std::chrono::milliseconds timeout) const;

    void set_telemetry_enabled(bool enabled) noexcept
    {
        telemetry_enabled_.store(enabled, std::memory_order_release);
    }

    [[nodiscard]] bool telemetry_enabled() const noexcept
    {
        return telemetry_enabled_.load(std::memory_order_acquire);
    }

    // Registers a callback invoked once when cancellation transitions from false to true.
    // If already cancelled, invokes the callback immediately on the calling thread.
    void on_cancel(std::function<void()> callback);

private:
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> telemetry_enabled_{false};
    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    std::string cancel_reason_;
    std::vector<std::function<void()>> cancel_callbacks_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASBATTLECONTROLTOKEN_H_
