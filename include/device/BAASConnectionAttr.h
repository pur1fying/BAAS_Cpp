#ifndef BAAS_CPP_DEVICE_BAASCONNECTIONATTR_H_
#define BAAS_CPP_DEVICE_BAASCONNECTIONATTR_H_

#include <string>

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
    explicit BAASConnectionAttr(const DeviceConnectConfig& cfg);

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
        std::size_t i = 0;
        for (int part = 0; part < 5; ++part) {
            const std::size_t start = i;
            while (i < serial.size() && serial[i] >= '0' && serial[i] <= '9') {
                ++i;
            }
            if (i == start) {
                return false;
            }
            if (part < 4 && (i >= serial.size() || serial[i++] != (part < 3 ? '.' : ':'))) {
                return false;
            }
        }
        return i == serial.size();
    }

    [[nodiscard]] inline bool is_over_http() const
    {
        return serial.starts_with("http://") || serial.starts_with("https://");
    }

    [[nodiscard]] inline bool is_chinac_phone_cloud() const
    {
        return serial.size() >= 4 &&
               serial.compare(serial.size() - 4, 3, ":30") == 0 &&
               serial.back() >= '0' && serial.back() <= '9';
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
    std::string serial;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_BAASCONNECTIONATTR_H_
