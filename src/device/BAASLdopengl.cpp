#include "device/BAASLdopengl.h"

#ifdef _WIN32

#include <filesystem>
#include <sstream>
#include <vector>

#include "BAASGlobals.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASSystemUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.ldopengl");

} // namespace

std::mutex BAASLdopengl::connections_mutex;
std::map<int, std::shared_ptr<BAASLdopengl>> BAASLdopengl::connections;

std::shared_ptr<BAASLdopengl> BAASLdopengl::get_instance(BAASConnection* connection)
{
    std::lock_guard<std::mutex> lock(connections_mutex);
    const int id = BAASConnectionAttr::LDPlayer_serial2instance_id(connection->get_serial());
    auto it = connections.find(id);
    if (it != connections.end() && it->second != nullptr) {
        return it->second;
    }
    auto created = std::make_shared<BAASLdopengl>(connection);
    connections[created->instance_id] = created;
    return created;
}

BAASLdopengl::BAASLdopengl(const std::string& installPath)
    : ldplayer_install_path(installPath),
      serial("127.0.0.1:5555")
{
    init_dll();
}

BAASLdopengl::BAASLdopengl(BAASConnection* connection)
    : ldplayer_install_path(connection->emulator_folder_path()),
      serial(connection->get_serial())
{
    init_dll();
    detect_ldplayer_instance();
    shot_instance = static_cast<IScreenShotClass*>(
            createShotInstance(static_cast<unsigned int>(instance_id), emu_info.playerPid)
    );
    if (shot_instance == nullptr) {
        throw LDOpenGLError("CreateScreenShotInstance returned nullptr");
    }
}

BAASLdopengl::~BAASLdopengl()
{
    if (shot_instance != nullptr) {
        shot_instance->release();
        shot_instance = nullptr;
    }
    if (hDllInst != nullptr) {
        FreeLibrary(hDllInst);
        hDllInst = nullptr;
    }
}

void BAASLdopengl::detect_ldplayer_instance()
{
    instance_id = BAASConnectionAttr::LDPlayer_serial2instance_id(serial);
    BAAS_LOG_INFO(kLog, "ldopengl.detect_instance", "instance_id", instance_id);

    if (instance_id == -1) {
        BAAS_LOG_ERROR(kLog, "ldopengl.invalid_serial", "serial", serial);
        throw LDOpenGLError("serial not valid");
    }

    std::filesystem::path install_dir;
    if (!BAASTextUtil::try_utf8_to_path(ldplayer_install_path, install_dir) ||
        !std::filesystem::exists(install_dir / "ldconsole.exe")) {
        install_dir = std::filesystem::path(ldplayer_install_path);
    }
    const std::filesystem::path console_exe = install_dir / "ldconsole.exe";
    if (!std::filesystem::exists(console_exe)) {
        BAAS_LOG_ERROR(kLog, "ldopengl.ldconsole_missing", "install_path", ldplayer_install_path);
        throw LDOpenGLError("ldconsole.exe not found");
    }

    BAASProcessOptions options;
    options.capture_stdout = true;
    options.capture_stderr = false;
    options.timeout_ms = 10000;
    const BAASProcessResult proc_res = BAASSystemUtil::run_process(console_exe, {"list2"}, options);
    if (!proc_res.launched) {
        throw RuntimeError("Failed to execute ldconsole.exe list2: " + proc_res.error_message);
    }
    const std::string& ret = proc_res.stdout_text;

    std::istringstream iss(ret);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::vector<std::string> fields;
        BAASStringUtil::stringSplit(line, ",", fields);
        if (fields.size() < 10) {
            continue;
        }
        try {
            const unsigned int idx = static_cast<unsigned int>(std::stoul(fields[0]));
            if (static_cast<int>(idx) != instance_id) {
                continue;
            }
            emu_info.index = idx;
            emu_info.name = fields[1];
            emu_info.topWnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(std::stoull(fields[2])));
            emu_info.bndWnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(std::stoull(fields[3])));
            emu_info.sysBoot = std::stoi(fields[4]) != 0;
            emu_info.playerPid = static_cast<DWORD>(std::stoul(fields[5]));
            emu_info.vboxPid = static_cast<DWORD>(std::stoul(fields[6]));
            emu_info.width = static_cast<unsigned int>(std::stoul(fields[7]));
            emu_info.height = static_cast<unsigned int>(std::stoul(fields[8]));
            emu_info.dpi = static_cast<unsigned int>(std::stoul(fields[9]));

            resolution = {static_cast<int>(emu_info.height), static_cast<int>(emu_info.width)};
            BAAS_LOG_INFO(
                    kLog,
                    "ldopengl.instance_found",
                    "index",
                    emu_info.index,
                    "width",
                    emu_info.width,
                    "height",
                    emu_info.height,
                    "pid",
                    static_cast<std::uint64_t>(emu_info.playerPid)
            );
            return;
        } catch (const std::exception&) {
            continue;
        }
    }

    BAAS_LOG_ERROR(kLog, "ldopengl.instance_not_found", "instance_id", instance_id);
    throw LDOpenGLError("LDPlayer instance not found");
}

void BAASLdopengl::init_dll()
{
    const std::filesystem::path dll_path = std::filesystem::path(ldplayer_install_path) / "ldopengl64.dll";
    if (!std::filesystem::exists(dll_path)) {
        BAAS_LOG_ERROR(kLog, "ldopengl.dll_missing", "install_path", ldplayer_install_path);
        throw LDOpenGLError("ldopengl64.dll not found");
    }
    hDllInst = LoadLibraryW(dll_path.c_str());
    if (hDllInst == nullptr) {
        BAAS_LOG_ERROR(kLog, "ldopengl.load_library_failed", "path", dll_path);
        throw LDOpenGLError("Load ldopengl64.dll failed");
    }
    createShotInstance = reinterpret_cast<CreateShotInstance>(
            GetProcAddress(hDllInst, "CreateScreenShotInstance")
    );
    if (createShotInstance == nullptr) {
        FreeLibrary(hDllInst);
        hDllInst = nullptr;
        BAAS_LOG_ERROR(kLog, "ldopengl.get_proc_address_failed", "symbol", "CreateScreenShotInstance");
        throw LDOpenGLError("GetProcAddress failed");
    }
}

void BAASLdopengl::release(int id)
{
    std::lock_guard<std::mutex> lock(connections_mutex);
    auto it = connections.find(id);
    if (it != connections.end() && it->second.use_count() <= 1) {
        connections.erase(it);
    }
}

void BAASLdopengl::screenshot(cv::Mat& image)
{
    void* ptr = shot_instance != nullptr ? shot_instance->cap() : nullptr;
    if (ptr == nullptr) {
        BAAS_LOG_ERROR(kLog, "ldopengl.screenshot_failed");
        throw LDOpenGLError("screenshot failed");
    }

    cv::Mat raw(resolution.first, resolution.second, CV_8UC3, static_cast<unsigned char*>(ptr));
    cv::flip(raw, image, 0);
}

BAAS_NAMESPACE_END

#endif // _WIN32
