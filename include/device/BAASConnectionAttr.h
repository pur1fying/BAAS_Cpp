#ifndef BAAS_CPP_DEVICE_BAASCONNECTIONATTR_H_
#define BAAS_CPP_DEVICE_BAASCONNECTIONATTR_H_

#include <string>

#include "BAASLogger.h"
#include "config/BAASUserConfig.h"
#include "device/utils.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

struct DeviceConnectConfig {
    std::string serial = "auto";
    std::string package_name = "auto";
    std::string server = "auto";
    std::string language = "auto";
    std::string emulator_folder_path;

    [[nodiscard]] static DeviceConnectConfig from_user_config(const BAASUserConfig& cfg);
};

struct ResolvedDeviceInfo {
    std::string serial;
    std::string package_name;
    std::string activity_name;
    std::string server;
    std::string language;
    std::string emulator_folder_path;
};

class BAASConnectionAttr {
public:
    explicit BAASConnectionAttr(
            const DeviceConnectConfig& cfg,
            BAASLogger* logger = nullptr
    );

    explicit BAASConnectionAttr(const BAASUserConfig& cfg);

    explicit BAASConnectionAttr(BAASUserConfig* cfg);

    explicit BAASConnectionAttr(const std::string& cfg_path);

    virtual ~BAASConnectionAttr() = default;

    [[nodiscard]] static std::string adb_binary();

    [[nodiscard]] static std::string revise_serial_value(std::string value);

    void revise_serial();

    void serial_check();

    [[nodiscard]] inline int port() const
    {
        return serial2port(serial);
    }

    [[nodiscard]] inline bool is_mumu12_family() const
    {
        const int p = port();
        return p >= 16384 && p <= 17408;
    }

    [[nodiscard]] inline bool is_mumu_family() const
    {
        const int p = port();
        return p == 7555 || is_mumu12_family();
    }

    [[nodiscard]] inline bool is_nox_family() const
    {
        const int p = port();
        return p >= 62001 && p <= 63025;
    }

    [[nodiscard]] inline bool is_wsa() const
    {
        return serial.starts_with("wsa");
    }

    [[nodiscard]] inline bool is_emulator() const
    {
        return serial.starts_with("emulator-") || serial.starts_with("127.0.0.1:");
    }

    [[nodiscard]] inline bool is_network_device() const
    {
        return BAASStringUtil::re_match(serial, R"(\d+\.\d+\.\d+\.\d+:\d+)");
    }

    [[nodiscard]] inline bool is_over_http() const
    {
        return BAASStringUtil::re_match(serial, R"(^https?://)");
    }

    [[nodiscard]] inline bool is_chinac_phone_cloud() const
    {
        return BAASStringUtil::re_match(serial, R"(:30[0-9]$)");
    }

    [[nodiscard]] inline bool is_bluestacks4_hyperv() const
    {
        return serial.find("bluestacks4-hyperv") != std::string::npos;
    }

    [[nodiscard]] inline bool is_bluestacks5_hyperv() const
    {
        return serial.find("bluestacks5-hyperv") != std::string::npos;
    }

    [[nodiscard]] inline bool is_bluestacks_hyperv() const
    {
        return is_bluestacks4_hyperv() || is_bluestacks5_hyperv();
    }

    [[nodiscard]] inline BAASLogger* get_logger() const noexcept
    {
        return logger;
    }

    [[nodiscard]] inline const std::string& get_serial() const noexcept
    {
        return serial;
    }

    [[nodiscard]] inline const DeviceConnectConfig& connect_config() const noexcept
    {
        return connect_cfg_;
    }

    [[nodiscard]] static int LDPlayer_serial2instance_id(const std::string& serial);

protected:
    DeviceConnectConfig connect_cfg_;
    BAASLogger* logger = nullptr;
    std::string serial;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_BAASCONNECTIONATTR_H_
