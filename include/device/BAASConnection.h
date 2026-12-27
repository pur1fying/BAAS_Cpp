#ifndef BAAS_CPP_DEVICE_BAASCONNECTION_H_
#define BAAS_CPP_DEVICE_BAASCONNECTION_H_

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "device/BAASConnectionAttr.h"

BAAS_NAMESPACE_BEGIN

class BAASAdbConnection;
class BAASAdbDevice;

class BAASConnection : public BAASConnectionAttr {
public:
    explicit BAASConnection(const DeviceConnectConfig& cfg);

    explicit BAASConnection(const BAASUserConfig& cfg);

    explicit BAASConnection(BAASUserConfig* cfg);

    explicit BAASConnection(const std::string& cfg_path);

    ~BAASConnection() override = default;

    void brute_force_connect(std::vector<std::pair<std::string, int>>& devices);

    void detect_device();

    [[nodiscard]] static std::pair<std::string, std::string> port_emu_pair_serial(const std::string& serial);

    int adb_push(
            const std::string& local,
            const std::string& remote
    );

    std::string adb_command(const std::string& command);

    std::string adb_shell_bytes(const std::string& command);

    std::string adb_shell_bytes(const std::vector<std::string>& commandList);

    // Execute an ADB shell command and return the raw binary response without stripping trailing CR/LF.
    std::string adb_shell_raw_bytes(const std::string& command);

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> adb_shell_stream(const std::string& command);

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> adb_shell_stream(const std::vector<std::string>& commandList);

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> create_connection(
            const std::string& network,
            const std::string& address
    );

    bool clear_cache(const std::string& package);

    void current_app(
            std::string& pkg,
            std::string& activity,
            int& pid
    );

    void app_stop(const std::string& package);

    void app_start(const std::string& package);

    void app_start(
            const std::string& package,
            const std::string& activity
    );

    void start_self();

    std::string adb_getprop(const std::string& name);

    std::string nemud_app_keep_alive();

    [[nodiscard]] std::unique_ptr<BAASAdbDevice> adb_device();

    int sdk_ver();

    std::string cpu_abi();

    bool is_avd(const std::string& target_serial);

    void check_mumu_app_keep_alive();

    bool is_mumu_over_version_356();

    void list_package(std::vector<std::string>& packages);

    void list_all_known_packages(std::vector<std::string>& packages);

    void auto_detect_package();

    [[nodiscard]] inline const std::string& get_package_name() const noexcept
    {
        return resolved_.package_name;
    }

    [[nodiscard]] inline const std::string& get_server() const noexcept
    {
        return resolved_.server;
    }

    [[nodiscard]] inline const std::string& get_language() const noexcept
    {
        return resolved_.language;
    }

    [[nodiscard]] inline const std::string& emulator_folder_path() const noexcept
    {
        return resolved_.emulator_folder_path;
    }

    [[nodiscard]] inline const ResolvedDeviceInfo& resolved_info() const noexcept
    {
        return resolved_;
    }

    void detect_package();

    void set_activity();

    void set_server();

    void set_language();

    void auto_detect_language();

private:
    void init_session();

    void adb_connect();

    ResolvedDeviceInfo resolved_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_BAASCONNECTION_H_
