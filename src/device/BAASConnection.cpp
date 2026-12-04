#include "device/BAASConnection.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <regex>

#include "BAASExceptions.h"
#include "BAASImageResource.h"
#include "config/BAASStaticConfig.h"
#include "config/GameServer.h"
#include "device/BAASAdbUtils.h"

BAAS_NAMESPACE_BEGIN

BAASConnection::BAASConnection(
        const DeviceConnectConfig& cfg,
        BAASLogger* explicit_logger
)
    : BAASConnectionAttr(cfg, explicit_logger)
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
    if (resource != nullptr) {
        resource->load(resolved_.server, resolved_.language);
    }
    check_mumu_app_keep_alive();
}

int BAASConnection::sdk_ver()
{
    const std::string t = adb_getprop("ro.build.version.sdk");
    if (logger != nullptr) {
        logger->BAASInfo("SDK Version : " + t);
    }
    try {
        return std::stoi(t);
    } catch (const std::exception&) {
        if (logger != nullptr) {
            logger->BAASWarn("Invalid SDK Version : " + t);
        }
        return 0;
    }
}

std::string BAASConnection::cpu_abi()
{
    std::string res = adb_getprop("ro.product.cpu.abi");
    if (res.empty()) {
        if (logger != nullptr) {
            logger->BAASError("Invalid CPU ABI : " + res);
        }
        return res;
    }
    if (res.back() == '\n') {
        res.pop_back();
    }
    return res;
}

void BAASConnection::detect_device()
{
    if (logger != nullptr) {
        logger->hr("Detect Device");
    }
    std::vector<std::pair<std::string, int>> d;
    int n_available = 0;
    std::vector<std::string> unavailable;
    std::vector<std::string> available;
    for (int j = 1; j <= 2; ++j) {
        n_available = 0;
        unavailable.clear();
        available.clear();
        BAASAdbClient::list_device(d);
        if (logger != nullptr) {
            logger->BAASInfo("Available devices are listed below, choose the one you want to run BAAS on.");
        }
        for (const auto& item : d) {
            if (item.second == 1) {
                ++n_available;
                if (logger != nullptr) {
                    logger->BAASInfo(std::to_string(n_available) + " : [ " + item.first + " ]");
                }
                available.push_back(item.first);
            } else {
                unavailable.push_back(item.first);
            }
        }
        if (n_available == 0 && logger != nullptr) {
            logger->BAASInfo("No available device. Please check your device connection.");
        }
        if (!unavailable.empty() && logger != nullptr) {
            logger->BAASWarn("Detected but unavailable devices are listed below.");
            for (std::size_t i = 0; i < unavailable.size(); ++i) {
                logger->BAASWarn(std::to_string(i + 1) + " : [ " + unavailable[i] + " ]");
            }
        }
        if (serial == "auto" && n_available == 0) {
            if (logger != nullptr) {
                logger->BAASWarn("No available device found.");
            }
            brute_force_connect(d);
        } else {
            break;
        }
    }

    if (serial == "auto") {
        if (n_available == 0) {
            if (logger != nullptr) {
                logger->BAASCritical(
                        "No available device found, please set the exact serial in the config [ /emulator/serial ]."
                );
            }
            throw RequestHumanTakeOver("No available device found.");
        }
        if (n_available == 1) {
            if (logger != nullptr) {
                logger->BAASInfo("Auto device detection found only one device, using it");
            }
            serial = available[0];
        } else if (n_available == 2 &&
                   ((available[0] == "127.0.0.1:7555" && available[1] == "127.0.0.1:16384") ||
                    (available[1] == "127.0.0.1:7555" && available[0] == "127.0.0.1:16384"))) {
            if (logger != nullptr) {
                logger->BAASInfo("Find Same MuMu12 Device, using it");
            }
            serial = "127.0.0.1:16384";
        } else {
            if (logger != nullptr) {
                logger->BAASCritical(
                        "Multiple devices found, choose the one you want to run and fill in the config [ /emulator/serial ]."
                );
            }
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
            if (logger != nullptr) {
                logger->BAASInfo(
                        "Find LDPlayer device serial pair [ " + port_device.first + " ] and [ " + emu_device.first +
                        " ]"
                );
                logger->BAASInfo("Using the online one : port_device [ " + port_device.first + " ]");
            }
            serial = port_device.first;
        } else if (port_device.second == 0 && emu_device.second == 1) {
            if (logger != nullptr) {
                logger->BAASInfo(
                        "Find LDPlayer device serial pair [ " + port_device.first + " ] and [ " + emu_device.first +
                        " ]"
                );
                logger->BAASInfo("Using the online one : emu_device [ " + emu_device.first + " ]");
            }
            serial = emu_device.first;
        } else {
            const bool found = std::find(available.begin(), available.end(), serial) != available.end();
            if (found) {
                if (logger != nullptr) {
                    logger->BAASInfo("LDPlayer device serial [ " + serial + " ] is online.");
                }
            } else {
                if (logger != nullptr) {
                    logger->BAASInfo("Current serial [ " + serial + " ] is not online, try to find it's twin serial.");
                }
                if (port_device.second == 1) {
                    if (logger != nullptr) {
                        logger->BAASInfo("Twin port_serial [ " + port_device.first + " ] is online, using it.");
                    }
                    serial = port_device.first;
                } else if (emu_device.second == 1) {
                    if (logger != nullptr) {
                        logger->BAASInfo("Twin emu_serial [ " + emu_device.first + " ] is online, using it.");
                    }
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
                if (logger != nullptr) {
                    logger->BAASWarn("Redirect MuMu12 from [ " + serial + " ] to [ " + may_mumu_d[0] + " ]");
                }
                serial = may_mumu_d[0];
                break;
            }
            if (may_mumu_d.size() >= 2) {
                if (logger != nullptr) {
                    logger->BAASWarn("Multiple MuMu12 devices found, cannot redirect.");
                }
                break;
            }
            if (is_mumu_over_version_356()) {
                if (logger != nullptr) {
                    logger->BAASWarn("Device [ " + serial + " ] is MuMu12 but corresponding port not found.");
                }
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
            if (logger != nullptr) {
                logger->BAASWarn("MuMu12 device [ " + serial + " ] not online, search port near by.");
            }
            for (const auto& item : available) {
                const int diff = std::abs(serial2port(item) - this_port);
                if (diff <= 2) {
                    if (logger != nullptr) {
                        logger->BAASInfo("Assume MuMu12 device serial switch from [ " + serial + " ] to [ " + item + " ]");
                    }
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
                if (logger != nullptr) {
                    logger->BAASWarn("Device [ " + item.first + " ] is offline, disconnect it before connecting.");
                }
                adb.disconnect(item.first);
                break;
            case 1:
                if (logger != nullptr) {
                    logger->BAASInfo("Find Device [ " + item.first + " ] online.");
                }
                break;
            case 2:
                if (logger != nullptr) {
                    logger->BAASWarn(
                            "Device [ " + item.first + " ] is unauthorized, please accept ADB debugging on your device."
                    );
                }
                break;
            default:
                if (logger != nullptr) {
                    logger->BAASWarn("Device [ " + item.first + " ] is having a unknown status.");
                }
                break;
        }
    }

    if (serial.find("emulator-") != std::string::npos) {
        if (logger != nullptr) {
            logger->BAASInfo(serial + " is an emulator-* serial, skip adb connect.");
        }
        return;
    }
    if (BAASStringUtil::re_match(serial, R"([a-zA-Z0-9]+$)")) {
        if (logger != nullptr) {
            logger->BAASInfo("Serial [ " + serial + " ] seems to be an Android serial, skip adb connect");
        }
        return;
    }

    for (int i = 1; i <= 3; ++i) {
        const std::string msg = adb.connect(serial);
        if (logger != nullptr) {
            logger->BAASInfo(msg);
        }
        if (msg.find("connected") != std::string::npos) {
            return;
        }
        if (msg.find("bad port") != std::string::npos) {
            if (logger != nullptr) {
                logger->BAASError(msg);
            }
            throw RequestHumanTakeOver("Serial Incorrect.");
        }
        if (msg.find("10061") != std::string::npos) {
            if (logger != nullptr) {
                logger->BAASError(msg);
                logger->BAASError("No such device exists, please restart the emulator or set a correct serial.");
            }
            throw EmulatorNotRunningError("No such device exists.");
        }
    }
    if (logger != nullptr) {
        logger->BAASWarn("Failed to connect [ " + serial + " ] after 3 trials, assume connected.");
    }
    detect_device();
}

void BAASConnection::brute_force_connect(std::vector<std::pair<std::string, int>>& devices)
{
    if (logger != nullptr) {
        logger->hr("Brute Force Connect");
    }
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
        if (logger != nullptr) {
            logger->BAASCritical("Please close the [ MuMu app_keep_alive ] option in the MuMu settings.");
        }
        throw RequestHumanTakeOver("MuMu app_keep_alive is enabled.");
    }
    if (logger != nullptr) {
        logger->BAASWarn("Unknown nemud.app_keep_alive value : " + res);
    }
}

std::string BAASConnection::nemud_app_keep_alive()
{
    const std::string t = adb_getprop("nemud.app_keep_alive");
    if (logger != nullptr) {
        logger->BAASInfo("nemud.app_keep_alive : " + t);
    }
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
    if (logger != nullptr) {
        logger->BAASInfo("Get Package List");
    }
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
    const std::vector<std::string> valid_packages = static_config->valid_packages();
    assert(!valid_packages.empty());
    std::vector<std::string> packages_in_device;
    list_package(packages_in_device);
    for (const auto& pkg : packages_in_device) {
        if (std::find(valid_packages.begin(), valid_packages.end(), pkg) != valid_packages.end()) {
            packages.push_back(pkg);
        }
    }
    if (logger != nullptr) {
        logger->BAASInfo("Packages Found in device [ " + serial + " ] are listed below.");
        for (std::size_t i = 0; i < packages.size(); ++i) {
            logger->BAASInfo(std::to_string(i + 1) + " : [ " + packages[i] + " ]");
        }
    }
}

void BAASConnection::auto_detect_package()
{
    if (logger != nullptr) {
        logger->BAASInfo("Auto Detect Package");
    }
    std::vector<std::string> packages;
    list_all_known_packages(packages);
    if (packages.empty()) {
        if (logger != nullptr) {
            logger->BAASCritical(
                    "No Blue Archive package found in device [ " + serial + " ], please install game first."
            );
        }
        throw RequestHumanTakeOver("No valid package found.");
    }
    if (packages.size() == 1) {
        if (logger != nullptr) {
            logger->BAASInfo("Auto package detection found only one package, using it.");
        }
        resolved_.package_name = packages[0];
        return;
    }
    if (logger != nullptr) {
        logger->BAASCritical(
                "Multiple packages found, choose the one you want to run and fill in the config [ /emulator/package_name ]."
        );
    }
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
    if (logger != nullptr) {
        logger->BAASInfo("Clear Cache for package [ " + package + " ]");
    }
    const std::string res = adb_shell_bytes("pm clear " + package);
    if (res.find("Success") != std::string::npos) {
        return true;
    }
    if (logger != nullptr) {
        logger->BAASError("Clear Cache Failed." + res);
    }
    return false;
}

void BAASConnection::current_app(
        std::string& pkg,
        std::string& activity,
        int& pid
)
{
    if (logger != nullptr) {
        logger->BAASInfo("Get Current App");
    }
    const std::string res = adb_shell_bytes("dumpsys activity top");
    std::vector<std::smatch> m;
    const std::string pat = R"(ACTIVITY ([^\s]+)/([^/\s]+) \w+ pid=(\d+))";
    BAASStringUtil::re_find_all(res, pat, m);
    if (m.empty()) {
        if (logger != nullptr) {
            logger->BAASError("No current app found.");
        }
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
    if (logger != nullptr) {
        logger->BAASInfo("GameServer : " + resolved_.server);
    }
}

void BAASConnection::set_language()
{
    resolved_.language = connect_cfg_.language.empty() ? "auto" : connect_cfg_.language;
    if (resolved_.language == "auto") {
        auto_detect_language();
    }
    if (logger != nullptr) {
        logger->BAASInfo("Language : " + resolved_.language);
    }
}

void BAASConnection::detect_package()
{
    resolved_.package_name = connect_cfg_.package_name.empty() ? "auto" : connect_cfg_.package_name;
    if (resolved_.package_name == "auto") {
        auto_detect_package();
        return;
    }

    if (logger != nullptr) {
        logger->BAASInfo("Check package [ " + resolved_.package_name + " ] exist.");
    }
    std::vector<std::string> packages;
    list_all_known_packages(packages);
    if (std::find(packages.begin(), packages.end(), resolved_.package_name) == packages.end()) {
        if (logger != nullptr) {
            logger->BAASCritical(
                    "Package [ " + resolved_.package_name + " ] not found in device [ " + serial +
                    " ], please install game first."
            );
        }
        throw RequestHumanTakeOver("Package not found.");
    }
    if (logger != nullptr) {
        logger->BAASInfo("Package Matched");
    }
}

void BAASConnection::set_activity()
{
    resolved_.activity_name = static_config->getString("/activity_name/" + resolved_.package_name);
    if (logger != nullptr) {
        if (resolved_.activity_name.empty()) {
            logger->BAASInfo("Activity name not found");
        } else {
            logger->BAASInfo("Activity name : [ " + resolved_.activity_name + " ]");
        }
    }
}

void BAASConnection::auto_detect_language()
{
    const auto languages = static_config->get<std::vector<std::string>>(
            "/server_language_choice/" + resolved_.server
    );
    assert(!languages.empty());
    if (languages.size() == 1) {
        resolved_.language = languages[0];
        return;
    }
    if (logger != nullptr) {
        logger->BAASCritical(
                "Multiple languages found, choose the one you want to run and fill in the config [ /emulator/language ]."
        );
    }
    throw RequestHumanTakeOver("Multiple languages detected.");
}

BAAS_NAMESPACE_END
