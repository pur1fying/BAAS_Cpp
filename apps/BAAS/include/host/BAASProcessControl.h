#ifndef BAAS_CPP_HOST_BAASPROCESSCONTROL_H_
#define BAAS_CPP_HOST_BAASPROCESSCONTROL_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "core_defines.h"
#include "host/BAASBattleControlToken.h"

BAAS_NAMESPACE_BEGIN

struct BAASProcessControlConfig {
    std::int64_t parent_pid = 0;
    bool handle_os_signals = true;
    std::shared_ptr<BAASBattleControlToken> control_token;
    std::function<void(const std::string& reason)> on_stop;
};

// Event-driven parent-PID watchdog (Win32 OpenProcess(SYNCHRONIZE) wait; Linux pidfd_open /
// POSIX ppid+proc-stat fallback) and OS signal bridge into BAASBattleControlToken.
class BAASProcessControl {
public:
    BAASProcessControl();
    explicit BAASProcessControl(const BAASProcessControlConfig& config);
    ~BAASProcessControl() noexcept;

    BAASProcessControl(const BAASProcessControl&) = delete;
    BAASProcessControl& operator=(const BAASProcessControl&) = delete;
    BAASProcessControl(BAASProcessControl&&) = delete;
    BAASProcessControl& operator=(BAASProcessControl&&) = delete;

    void start(const BAASProcessControlConfig& config);
    void stop() noexcept;
    void request_stop(const std::string& reason = "manual_stop") noexcept;

    [[nodiscard]] bool is_stopping() const noexcept;
    [[nodiscard]] std::string stop_reason() const;

    [[nodiscard]] static std::int64_t current_pid() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASPROCESSCONTROL_H_
