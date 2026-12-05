#include "device/BAASConnectionAttr.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "RuntimePaths.h"
#include "config/BAASStaticConfig.h"
#include "device/BAASConnection.h"

BAAS_NAMESPACE_BEGIN

DeviceConnectConfig DeviceConnectConfig::from_user_config(const BAASUserConfig& cfg)
{
    DeviceConnectConfig out;
    out.serial = cfg.getString("/emulator/serial", "auto");
    out.package_name = cfg.getString("/emulator/package_name", "auto");
    out.server = cfg.getString("/emulator/server", "auto");
    out.language = cfg.getString("/emulator/language", "auto");
    out.emulator_folder_path = cfg.getPath("/emulator/emulator_folder_path", "").string();
    return out;
}

BAASConnectionAttr::BAASConnectionAttr(
        const DeviceConnectConfig& cfg,
        BAASLogger* explicit_logger
)
    : connect_cfg_(cfg),
      logger(explicit_logger != nullptr ? explicit_logger : BAASGlobalLogger),
      serial(cfg.serial)
{
    if (logger != nullptr) {
        logger->BAASInfo("Adb Binary : " + adb_binary());
    }
    serial_check();
}

BAASConnectionAttr::BAASConnectionAttr(const BAASUserConfig& cfg)
    : BAASConnectionAttr(DeviceConnectConfig::from_user_config(cfg), cfg.get_logger())
{
}

BAASConnectionAttr::BAASConnectionAttr(BAASUserConfig* cfg)
{
    if (cfg == nullptr) {
        throw ValueError("BAASConnectionAttr received null BAASUserConfig pointer.");
    }
    connect_cfg_ = DeviceConnectConfig::from_user_config(*cfg);
    logger = cfg->get_logger() != nullptr ? cfg->get_logger() : BAASGlobalLogger;
    if (logger != nullptr) {
        logger->BAASInfo("Adb Binary : " + adb_binary());
    }
    serial = connect_cfg_.serial;
    serial_check();
}

BAASConnectionAttr::BAASConnectionAttr(const std::string& cfg_path)
{
    const BAASUserConfig local_cfg(cfg_path);
    connect_cfg_ = DeviceConnectConfig::from_user_config(local_cfg);
    logger = local_cfg.get_logger() != nullptr ? local_cfg.get_logger() : BAASGlobalLogger;
    if (logger != nullptr) {
        logger->BAASInfo("Adb Binary : " + adb_binary());
    }
    serial = connect_cfg_.serial;
    serial_check();
}

std::string BAASConnectionAttr::adb_binary()
{
    const std::filesystem::path& runtime_adb = runtime_paths().adb_path;
    if (!runtime_adb.empty() && std::filesystem::exists(runtime_adb)) {
        return runtime_adb.string();
    }
    if (static_config != nullptr) {
        for (const auto& candidate : static_config->adb_binary_dirs()) {
            if (!candidate.empty() && std::filesystem::exists(candidate)) {
                return candidate;
            }
        }
    }
    return "adb";
}

void BAASConnectionAttr::serial_check()
{
    const std::string old = serial;
    revise_serial();
    if (old != serial && logger != nullptr) {
        logger->BAASWarn("Serial [ " + old + " ] is revised to [ " + serial + " ]");
    }
    if (logger != nullptr) {
        logger->BAASInfo("Serial : " + serial);
    }
}

std::string BAASConnectionAttr::revise_serial_value(std::string value)
{
    BAASStringUtil::stringReplace(" ", "", value);
    BAASStringUtil::stringReplace("。", ".", value);
    BAASStringUtil::stringReplace("，", ".", value);
    BAASStringUtil::stringReplace(",", ".", value);
    BAASStringUtil::stringReplace("：", ":", value);

    const bool all_digits = !value.empty() &&
                            std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                                return std::isdigit(ch) != 0;
                            });
    if (all_digits) {
        try {
            const int parsed_port = std::stoi(value);
            if (parsed_port > 1000 && parsed_port < 65536) {
                value = "127.0.0.1:" + std::to_string(parsed_port);
            }
        } catch (const std::exception&) {
        }
    }

    if (value.find("模拟") != std::string::npos) {
        std::string matched_ip;
        BAASStringUtil::re_find(value, R"(\d+\.\d+\.\d+\.\d+)", matched_ip);
        if (!matched_ip.empty()) {
            value = matched_ip;
        }
    }
    BAASStringUtil::stringReplace("12127.0.0.1", "127.0.0.1", value);
    BAASStringUtil::stringReplace("auto127.0.0.1", "127.0.0.1", value);
    return value;
}

void BAASConnectionAttr::revise_serial()
{
    serial = revise_serial_value(std::move(serial));
}

int BAASConnectionAttr::LDPlayer_serial2instance_id(const std::string& target_serial)
{
    const auto pair_serial = BAASConnection::port_emu_pair_serial(target_serial);
    const int p = serial2port(pair_serial.first);
    if (5555 <= p && p <= 5555 + 32) {
        return (p - 5555) / 2;
    }
    return -1;
}

BAAS_NAMESPACE_END
