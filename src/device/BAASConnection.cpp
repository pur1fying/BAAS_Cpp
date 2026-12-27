#include "device/BAASConnection.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <regex>

#include "BAASExceptions.h"
#include "config/BAASStaticConfig.h"
#include "config/GameServer.h"
#include "device/BAASAdbUtils.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.connection");

} // namespace

BAASConnection::BAASConnection(const DeviceConnectConfig& cfg)
    : BAASConnectionAttr(cfg)
{
    init_session();
}

BAASConnection::BAASConnection(const BAASUserConfig& cfg)
    : BAASConnectionAttr(cfg)
{
    init_session();
}

BAASConnection::BAASConnection(BAASUserConfig* cfg)
    : BAASConnectionAttr(cfg)
{
    init_session();
}

BAASConnection::BAASConnection(const std::string& cfg_path)
    : BAASConnectionAttr(cfg_path)
{
    init_session();
}

void BAASConnection::init_session()
{
    resolved_.emulator_folder_path = connect_cfg_.emulator_folder_path;
    detect_device();
    adb_connect();
    detect_package();
    set_server();
    set_activity();
    set_language();
    resolved_.serial = serial;
    check_mumu_app_keep_alive();
}

int BAASConnection::sdk_ver()
{
    const std::string t = adb_getprop("ro.build.version.sdk");
    BAAS_LOG_INFO(kLog, "device.sdk_version", "value", t);
    try {
        return std::stoi(t);
    } catch (const std::exception&) {
        BAAS_LOG_WARN(kLog, "device.sdk_version_invalid", "value", t);
        return 0;
    }
}

std::string BAASConnection::cpu_abi()
{
    std::string res = adb_getprop("ro.product.cpu.abi");
    if (res.empty()) {
        BAAS_LOG_ERROR(kLog, "device.cpu_abi_invalid");
        return res;
    }
    if (res.back() == '\n') {
        res.pop_back();
    }
    return res;
}

void BAASConnection::detect_device()
{
    BAAS_LOG_INFO(kLog, "device.detect_start", "configured_serial", serial);
    std::vector<std::pair<std::string, int>> d;
    int n_available = 0;
    std::vector<std::string> unavailable;
    std::vector<std::string> available;
    for (int j = 1; j <= 2; ++j) {
        n_available = 0;
        unavailable.clear();
        available.clear();
        BAASAdbClient::list_device(d);
        for (const auto& item : d) {
            if (item.second == 1) {
                ++n_available;
                BAAS_LOG_INFO(kLog, "device.available", "index", n_available, "serial", item.first);
                available.push_back(item.first);
            } else {
                unavailable.push_back(item.first);
            }
        }
        if (n_available == 0) {
            BAAS_LOG_INFO(kLog, "device.none_available");
        }
        if (!unavailable.empty()) {
            for (std::size_t i = 0; i < unavailable.size(); ++i) {
                BAAS_LOG_WARN(kLog, "device.unavailable", "index", i + 1, "serial", unavailable[i]);
            }
        }
        if (serial == "auto" && n_available == 0) {
            BAAS_LOG_WARN(kLog, "device.auto_brute_force_connect");
            brute_force_connect(d);
        } else {
            break;
        }
    }

    if (serial == "auto") {
        if (n_available == 0) {
            BAAS_LOG_CRIT(kLog, "device.none_found");
            throw RequestHumanTakeOver("No available device found.");
        }
        if (n_available == 1) {
            BAAS_LOG_INFO(kLog, "device.auto_selected", "serial", available[0]);
            serial = available[0];
        } else if (n_available == 2 &&
                   ((available[0] == "127.0.0.1:7555" && available[1] == "127.0.0.1:16384") ||
                    (available[1] == "127.0.0.1:7555" && available[0] == "127.0.0.1:16384"))) {
            BAAS_LOG_INFO(kLog, "device.mumu12_pair_selected", "serial", "127.0.0.1:16384");
            serial = "127.0.0.1:16384";
        } else {
            BAAS_LOG_CRIT(kLog, "device.multiple_found", "count", n_available);
            throw RequestHumanTakeOver("Multiple devices detected.");
        }
    }

    const auto p = port_emu_pair_serial(serial);
    if (!(p.first.empty() || p.second.empty())) {
        std::pair<std::string, int> port_device = {"", -1};
        std::pair<std::string, int> emu_device = {"", -1};
        for (const auto& item : d) {
            if (item.first == p.first) {
                port_device = item;
            }
            if (item.first == p.second) {
                emu_device = item;
            }
        }
        if (port_device.second == 1 && emu_device.second == 0) {
            BAAS_LOG_INFO(
                    kLog,
                    "device.ldplayer_pair_resolved",
                    "port_serial",
                    port_device.first,
                    "emu_serial",
                    emu_device.first,
                    "selected",
                    port_device.first
            );
            serial = port_device.first;
        } else if (port_device.second == 0 && emu_device.second == 1) {
            BAAS_LOG_INFO(
                    kLog,
                    "device.ldplayer_pair_resolved",
                    "port_serial",
                    port_device.first,
                    "emu_serial",
                    emu_device.first,
                    "selected",
                    emu_device.first
            );
            serial = emu_device.first;
        } else {
            const bool found = std::find(available.begin(), available.end(), serial) != available.end();
            if (found) {
                BAAS_LOG_INFO(kLog, "device.ldplayer_online", "serial", serial);
            } else {
                BAAS_LOG_INFO(kLog, "device.ldplayer_twin_lookup", "serial", serial);
                if (port_device.second == 1) {
                    BAAS_LOG_INFO(kLog, "device.ldplayer_twin_selected", "serial", port_device.first);
                    serial = port_device.first;
                } else if (emu_device.second == 1) {
                    BAAS_LOG_INFO(kLog, "device.ldplayer_twin_selected", "serial", emu_device.first);
                    serial = emu_device.first;
                }
            }
        }
    }

    if (serial == "127.0.0.1:7555") {
        std::vector<std::string> may_mumu_d;
        for (int i = 1; i <= 2; ++i) {
            may_mumu_d.clear();
            for (const auto& j : available) {
                if (isMuMuFamily(j)) {
                    may_mumu_d.push_back(j);
                }
            }
            if (may_mumu_d.size() == 1) {
                BAAS_LOG_WARN(kLog, "device.mumu12_redirected", "from", serial, "to", may_mumu_d[0]);
                serial = may_mumu_d[0];
                break;
            }
            if (may_mumu_d.size() >= 2) {
                BAAS_LOG_WARN(kLog, "device.mumu12_multiple_found", "count", may_mumu_d.size());
                break;
            }
            if (is_mumu_over_version_356()) {
                BAAS_LOG_WARN(kLog, "device.mumu12_port_missing", "serial", serial);
                brute_force_connect(d);
                available.clear();
                for (const auto& j : d) {
                    if (j.second == 1) {
                        available.push_back(j.first);
                    }
                }
            }
        }
    }

    if (is_mumu12_family()) {
        bool matched = false;
        const int this_port = serial2port(serial);
        for (const auto& item : available) {
            if (serial2port(item) == this_port) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            BAAS_LOG_WARN(kLog, "device.mumu12_nearby_port_search", "serial", serial);
            for (const auto& item : available) {
                const int diff = std::abs(serial2port(item) - this_port);
                if (diff <= 2) {
                    BAAS_LOG_INFO(kLog, "device.mumu12_port_switched", "from", serial, "to", item);
                    serial = item;
                    break;
                }
            }
        }
    }
    resolved_.serial = serial;
}

void BAASConnection::adb_connect()
{
    std::vector<std::pair<std::string, int>> d;
    BAASAdbClient::list_device(d);
    for (const auto& item : d) {
        switch (item.second) {
            case 0:
                BAAS_LOG_WARN(kLog, "device.adb_offline_disconnect", "serial", item.first);
                adb.disconnect(item.first);
                break;
            case 1:
                BAAS_LOG_INFO(kLog, "device.adb_online", "serial", item.first);
                break;
            case 2:
                BAAS_LOG_WARN(kLog, "device.adb_unauthorized", "serial", item.first);
                break;
            default:
                BAAS_LOG_WARN(kLog, "device.adb_unknown_status", "serial", item.first, "status", item.second);
                break;
        }
    }

    if (serial.find("emulator-") != std::string::npos) {
        BAAS_LOG_INFO(kLog, "device.adb_connect_skipped", "serial", serial, "reason", "emulator");
        return;
    }
    if (BAASStringUtil::re_match(serial, R"([a-zA-Z0-9]+$)")) {
        BAAS_LOG_INFO(kLog, "device.adb_connect_skipped", "serial", serial, "reason", "android_serial");
        return;
    }

    for (int i = 1; i <= 3; ++i) {
        const std::string msg = adb.connect(serial);
        BAAS_LOG_INFO(kLog, "device.adb_connect_reply", "serial", serial, "attempt", i, "message", msg);
        if (msg.find("connected") != std::string::npos) {
            return;
        }
        if (msg.find("bad port") != std::string::npos) {
            BAAS_LOG_ERROR(kLog, "device.adb_bad_port", "serial", serial, "message", msg);
            throw RequestHumanTakeOver("Serial Incorrect.");
        }
        if (msg.find("10061") != std::string::npos) {
            BAAS_LOG_ERROR(kLog, "device.adb_connection_refused", "serial", serial, "message", msg);
            throw EmulatorNotRunningError("No such device exists.");
        }
    }
    BAAS_LOG_WARN(kLog, "device.adb_connect_retries_exhausted", "serial", serial);
    detect_device();
}

void BAASConnection::brute_force_connect(std::vector<std::pair<std::string, int>>& devices)
{
    BAAS_LOG_INFO(kLog, "device.brute_force_connect");
    BAASAdbClient::list_device(devices);
    for (const auto& item : devices) {
        if (item.second == 1) {
            adb.connect(item.first);
        }
    }
    BAASAdbClient::list_device(devices);
}

std::pair<std::string, std::string> BAASConnection::port_emu_pair_serial(const std::string& target_serial)
{
    const int p = serial2port(target_serial);
    if (target_serial.starts_with("127.0.0.1:") && p >= 5555 && p <= 5555 + 32) {
        return {"127.0.0.1:" + std::to_string(p), "emulator-" + std::to_string(p - 1)};
    }
    if (target_serial.starts_with("emulator-") && p >= 5554 && p <= 5554 + 32) {
        return {"127.0.0.1:" + std::to_string(p + 1), "emulator-" + std::to_string(p)};
    }
    return {"", ""};
}

std::string BAASConnection::adb_shell_bytes(const std::string& command)
{
    BAASAdbDevice d(&adb, serial);
    std::string res;
    d.shellBytes(command, res);
    if (res.ends_with("\n")) {
        res.pop_back();
    }
    if (res.ends_with("\r")) {
        res.pop_back();
    }
    return res;
}

std::string BAASConnection::adb_shell_bytes(const std::vector<std::string>& commandList)
{
    BAASAdbDevice d(&adb, serial);
    std::string res;
    d.shellBytes(commandList, res);
    return res;
}

std::string BAASConnection::adb_shell_raw_bytes(const std::string& command)
{
    BAASAdbDevice d(&adb, serial);
    std::string res;
    d.shellBytes(command, res);
    return res;
}

std::string BAASConnection::adb_getprop(const std::string& name)
{
    return adb_shell_bytes("getprop " + name);
}

void BAASConnection::check_mumu_app_keep_alive()
{
    if (!is_mumu_family()) {
        return;
    }
    const std::string res = nemud_app_keep_alive();
    if (res.empty() || res == "false") {
        return;
    }
    if (res == "true") {
        BAAS_LOG_CRIT(kLog, "device.mumu_keep_alive_enabled");
        throw RequestHumanTakeOver("MuMu app_keep_alive is enabled.");
    }
    BAAS_LOG_WARN(kLog, "device.mumu_keep_alive_unknown", "value", res);
}

std::string BAASConnection::nemud_app_keep_alive()
{
    const std::string t = adb_getprop("nemud.app_keep_alive");
    BAAS_LOG_INFO(kLog, "device.mumu_keep_alive", "value", t);
    return t;
}

bool BAASConnection::is_avd(const std::string& target_serial)
{
    const auto p = BAASConnection::port_emu_pair_serial(target_serial);
    if (p.first.empty()) {
        return false;
    }
    if (adb_getprop("ro.hardware").find("ranchu") != std::string::npos) {
        return true;
    }
    if (adb_getprop("ro.hardware.audio.primary").find("goldfish") != std::string::npos) {
        return true;
    }
    return false;
}

bool BAASConnection::is_mumu_over_version_356()
{
    return !nemud_app_keep_alive().empty();
}

void BAASConnection::list_package(std::vector<std::string>& packages)
{
    BAAS_LOG_DEBUG(kLog, "device.list_packages");
    std::string res = adb_shell_bytes(R"(pm list packages)");
    BAASStringUtil::re_find_all(res, R"(package:([^\s]+))", packages);
    if (!packages.empty()) {
        return;
    }
    res = adb_shell_bytes(R"(dumpsys package | grep "Package \[")");
    BAASStringUtil::re_find_all(res, R"(Package \[([^\]]+)\])", packages);
}

void BAASConnection::list_all_known_packages(std::vector<std::string>& packages)
{
    packages.clear();
    const auto cfg = BAASStaticConfig::current_shared();
    if (!cfg) {
        throw RuntimeError("static_config is not initialized.");
    }
    const std::vector<std::string> valid_packages = cfg->valid_packages();
    if (valid_packages.empty()) {
        throw ValueError("Static config contains no valid_packages.");
    }
    std::vector<std::string> packages_in_device;
    list_package(packages_in_device);
    for (const auto& pkg : packages_in_device) {
        if (std::find(valid_packages.begin(), valid_packages.end(), pkg) != valid_packages.end()) {
            packages.push_back(pkg);
        }
    }
    BAAS_LOG_INFO(kLog, "device.known_packages_found", "serial", serial, "count", packages.size());
    for (std::size_t i = 0; i < packages.size(); ++i) {
        BAAS_LOG_INFO(kLog, "device.known_package", "index", i + 1, "package", packages[i]);
    }
}

void BAASConnection::auto_detect_package()
{
    BAAS_LOG_INFO(kLog, "device.auto_detect_package", "serial", serial);
    std::vector<std::string> packages;
    list_all_known_packages(packages);
    if (packages.empty()) {
        BAAS_LOG_CRIT(kLog, "device.no_valid_package", "serial", serial);
        throw RequestHumanTakeOver("No valid package found.");
    }
    if (packages.size() == 1) {
        BAAS_LOG_INFO(kLog, "device.package_auto_selected", "package", packages[0]);
        resolved_.package_name = packages[0];
        return;
    }
    BAAS_LOG_CRIT(kLog, "device.multiple_packages", "count", packages.size());
    throw RequestHumanTakeOver("Multiple packages detected.");
}

int BAASConnection::adb_push(
        const std::string& local,
        const std::string& remote
)
{
    BAASAdbDevice d(&adb, serial);
    return d.push(local, remote);
}

std::string BAASConnection::adb_command(const std::string& command)
{
    BAASAdbDevice d(&adb, serial);
    return d.getCommandResult(command);
}

std::unique_ptr<BAASAdbConnection> BAASConnection::adb_shell_stream(const std::string& command)
{
    BAASAdbDevice d(&adb, serial);
    return d.shellStream(command);
}

std::unique_ptr<BAASAdbConnection> BAASConnection::adb_shell_stream(const std::vector<std::string>& commandList)
{
    BAASAdbDevice d(&adb, serial);
    return d.shellStream(commandList);
}

std::unique_ptr<BAASAdbConnection> BAASConnection::create_connection(
        const std::string& network,
        const std::string& address
)
{
    BAASAdbDevice d(&adb, serial);
    return d.createConnection(network, address);
}

bool BAASConnection::clear_cache(const std::string& package)
{
    BAAS_LOG_INFO(kLog, "device.clear_cache", "package", package);
    const std::string res = adb_shell_bytes("pm clear " + package);
    if (res.find("Success") != std::string::npos) {
        return true;
    }
    BAAS_LOG_ERROR(kLog, "device.clear_cache_failed", "package", package, "output", res);
    return false;
}

void BAASConnection::current_app(
        std::string& pkg,
        std::string& activity,
        int& pid
)
{
    BAAS_LOG_DEBUG(kLog, "device.current_app");
    const std::string res = adb_shell_bytes("dumpsys activity top");
    std::vector<std::smatch> m;
    const std::string pat = R"(ACTIVITY ([^\s]+)/([^/\s]+) \w+ pid=(\d+))";
    BAASStringUtil::re_find_all(res, pat, m);
    if (m.empty()) {
        BAAS_LOG_ERROR(kLog, "device.current_app_not_found");
        throw RequestHumanTakeOver("Couldn't get focused app.");
    }
    const std::size_t tar = m.size() - 1;
    pkg = m[tar][1];
    activity = m[tar][2];
    pid = std::stoi(m[tar][3]);
}

void BAASConnection::app_stop(const std::string& package)
{
    adb_shell_bytes("am force-stop " + package);
}

void BAASConnection::app_start(const std::string& package)
{
    adb_shell_bytes("monkey -p " + package + " -c android.intent.category.LAUNCHER 1");
}

void BAASConnection::app_start(
        const std::string& package,
        const std::string& activity
)
{
    adb_shell_bytes(
            "am start -a android.intent.action.MAIN -c android.intent.category.LAUNCHER -n " + package + "/" +
            activity
    );
}

void BAASConnection::start_self()
{
    if (resolved_.activity_name.empty()) {
        app_start(resolved_.package_name);
    } else {
        app_start(resolved_.package_name, resolved_.activity_name);
    }
}

std::unique_ptr<BAASAdbDevice> BAASConnection::adb_device()
{
    return std::make_unique<BAASAdbDevice>(&adb, serial);
}

void BAASConnection::set_server()
{
    resolved_.server = GameServer::package2server(resolved_.package_name);
    BAAS_LOG_INFO(kLog, "device.server_resolved", "server", resolved_.server);
}

void BAASConnection::set_language()
{
    resolved_.language = connect_cfg_.language.empty() ? "auto" : connect_cfg_.language;
    if (resolved_.language == "auto") {
        auto_detect_language();
    }
    BAAS_LOG_INFO(kLog, "device.language_resolved", "language", resolved_.language);
}

void BAASConnection::detect_package()
{
    resolved_.package_name = connect_cfg_.package_name.empty() ? "auto" : connect_cfg_.package_name;
    if (resolved_.package_name == "auto") {
        auto_detect_package();
        return;
    }

    BAAS_LOG_INFO(kLog, "device.package_check", "package", resolved_.package_name);
    std::vector<std::string> packages;
    list_all_known_packages(packages);
    if (std::find(packages.begin(), packages.end(), resolved_.package_name) == packages.end()) {
        BAAS_LOG_CRIT(kLog, "device.package_not_found", "package", resolved_.package_name, "serial", serial);
        throw RequestHumanTakeOver("Package not found.");
    }
    BAAS_LOG_INFO(kLog, "device.package_matched", "package", resolved_.package_name);
}

void BAASConnection::set_activity()
{
    const auto cfg = BAASStaticConfig::current_shared();
    if (!cfg) {
        throw RuntimeError("static_config is not initialized.");
    }
    resolved_.activity_name = cfg->getString("/activity_name/" + resolved_.package_name);
    if (resolved_.activity_name.empty()) {
        BAAS_LOG_INFO(kLog, "device.activity_not_found", "package", resolved_.package_name);
    } else {
        BAAS_LOG_INFO(kLog, "device.activity_resolved", "activity", resolved_.activity_name);
    }
}

void BAASConnection::auto_detect_language()
{
    const auto cfg = BAASStaticConfig::current_shared();
    if (!cfg) {
        throw RuntimeError("static_config is not initialized.");
    }
    const auto languages = cfg->get<std::vector<std::string>>(
            "/server_language_choice/" + resolved_.server
    );
    if (languages.empty()) {
        throw ValueError("Static config contains no server_language_choice for server: " + resolved_.server);
    }
    if (languages.size() == 1) {
        resolved_.language = languages[0];
        return;
    }
    BAAS_LOG_CRIT(kLog, "device.multiple_languages", "server", resolved_.server, "count", languages.size());
    throw RequestHumanTakeOver("Multiple languages detected.");
}

BAAS_NAMESPACE_END
