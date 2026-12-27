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

[[nodiscard]] std::filesystem::path resolve_utf8_dir(const std::string& utf8_path)
{
    std::filesystem::path parsed;
    if (BAASTextUtil::try_utf8_to_path(utf8_path, parsed)) {
        return parsed;
    }
    return BAASTextUtil::utf8_to_path(utf8_path);
}

} // namespace

std::mutex BAASLdopengl::connections_mutex;
std::map<int, std::shared_ptr<BAASLdopengl>> BAASLdopengl::connections;

std::shared_ptr<BAASLdopengl> BAASLdopengl::get_instance(BAASConnection* connection)
{
    if (connection == nullptr) {
        throw LDOpenGLError("BAASLdopengl::get_instance received null connection");
    }
    std::lock_guard<std::mutex> lock(connections_mutex);
    const int id = BAASConnectionAttr::LDPlayer_serial2instance_id(connection->get_serial());
    auto it = connections.find(id);
    if (it != connections.end() && it->second != nullptr) {
        return it->second;
    }
    auto created = std::make_shared<BAASLdopengl>(connection);
    connections[created->get_instance_id()] = created;
    return created;
}

BAASLdopengl::BAASLdopengl(const std::string& installPath)
    : ldplayer_install_path(installPath),
      serial("127.0.0.1:5555")
{
    std::lock_guard<std::mutex> lock(op_mutex_);
    init_dll_locked();
}

BAASLdopengl::BAASLdopengl(BAASConnection* connection)
    : ldplayer_install_path(connection != nullptr ? connection->emulator_folder_path() : std::string()),
      serial(connection != nullptr ? connection->get_serial() : std::string())
{
    if (connection == nullptr) {
        throw LDOpenGLError("BAASLdopengl received null connection");
    }
    std::lock_guard<std::mutex> lock(op_mutex_);
    init_dll_locked();
    detect_ldplayer_instance_locked();
    auto* raw_shot = static_cast<IScreenShotClass*>(
            createShotInstance(static_cast<unsigned int>(instance_id), emu_info.playerPid)
    );
    if (raw_shot == nullptr) {
        throw LDOpenGLError("CreateScreenShotInstance returned nullptr");
    }
    shot_instance_.reset(raw_shot);
}

BAASLdopengl::~BAASLdopengl()
{
    std::lock_guard<std::mutex> lock(op_mutex_);
    // Release COM/vtable object before unloading ldopengl64.dll.
    shot_instance_.reset();
    createShotInstance = nullptr;
    dll_handle_.reset();
}

int BAASLdopengl::get_instance_id() const
{
    std::lock_guard<std::mutex> lock(op_mutex_);
    return instance_id;
}

std::pair<int, int> BAASLdopengl::get_screen_resolution() const
{
    std::lock_guard<std::mutex> lock(op_mutex_);
    return resolution;
}

void BAASLdopengl::detect_ldplayer_instance()
{
    std::lock_guard<std::mutex> lock(op_mutex_);
    detect_ldplayer_instance_locked();
}

void BAASLdopengl::detect_ldplayer_instance_locked()
{
    instance_id = BAASConnectionAttr::LDPlayer_serial2instance_id(serial);
    BAAS_LOG_INFO(kLog, "ldopengl.detect_instance", "instance_id", instance_id);

    if (instance_id == -1) {
        BAAS_LOG_ERROR(kLog, "ldopengl.invalid_serial", "serial", serial);
        throw LDOpenGLError("serial not valid");
    }

    const std::filesystem::path install_dir = resolve_utf8_dir(ldplayer_install_path);
    const std::filesystem::path console_exe = install_dir / L"ldconsole.exe";
    std::error_code ec;
    if (!std::filesystem::exists(console_exe, ec)) {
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
    if (proc_res.timed_out) {
        throw LDOpenGLError("ldconsole.exe list2 timed out");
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

void BAASLdopengl::init_dll_locked()
{
    const std::filesystem::path install_dir = resolve_utf8_dir(ldplayer_install_path);
    const std::filesystem::path dll_path = install_dir / L"ldopengl64.dll";
    std::error_code ec;
    if (!std::filesystem::exists(dll_path, ec)) {
        BAAS_LOG_ERROR(kLog, "ldopengl.dll_missing", "install_path", ldplayer_install_path);
        throw LDOpenGLError("ldopengl64.dll not found");
    }

    const std::wstring wide_dll = dll_path.wstring();
    HMODULE loaded = LoadLibraryExW(
            wide_dll.c_str(),
            nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
    );
    if (loaded == nullptr) {
        loaded = LoadLibraryW(wide_dll.c_str());
    }
    if (loaded == nullptr) {
        const DWORD err = GetLastError();
        BAAS_LOG_ERROR(
                kLog,
                "ldopengl.load_library_failed",
                "path",
                dll_path,
                "win32_error",
                static_cast<std::uint64_t>(err)
        );
        throw LDOpenGLError("Load ldopengl64.dll failed");
    }

    ScopedModule guard(loaded);
    auto proc = reinterpret_cast<CreateShotInstance>(
            GetProcAddress(guard.get(), "CreateScreenShotInstance")
    );
    if (proc == nullptr) {
        BAAS_LOG_ERROR(kLog, "ldopengl.get_proc_address_failed", "symbol", "CreateScreenShotInstance");
        throw LDOpenGLError("GetProcAddress failed");
    }

    dll_handle_ = std::move(guard);
    createShotInstance = proc;
}

void BAASLdopengl::release(int id)
{
    std::shared_ptr<BAASLdopengl> to_destroy;
    {
        std::lock_guard<std::mutex> lock(connections_mutex);
        auto it = connections.find(id);
        if (it != connections.end() && it->second.use_count() <= 1) {
            to_destroy = std::move(it->second);
            connections.erase(it);
        }
    }
    to_destroy.reset();
}

void BAASLdopengl::screenshot(cv::Mat& image)
{
    std::lock_guard<std::mutex> lock(op_mutex_);
    if (!shot_instance_ || resolution.first <= 0 || resolution.second <= 0) {
        BAAS_LOG_ERROR(kLog, "ldopengl.screenshot_uninitialized");
        throw LDOpenGLError("screenshot failed: instance not initialized");
    }
    void* ptr = shot_instance_->cap();
    if (ptr == nullptr) {
        BAAS_LOG_ERROR(kLog, "ldopengl.screenshot_failed");
        throw LDOpenGLError("screenshot failed");
    }

    cv::Mat raw(resolution.first, resolution.second, CV_8UC3, static_cast<unsigned char*>(ptr));
    cv::flip(raw, image, 0);
}

BAAS_NAMESPACE_END

#endif // _WIN32
