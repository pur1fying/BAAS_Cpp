#include "device/BAASLdopengl.h"

#ifdef _WIN32

#include <filesystem>
#include <sstream>
#include <vector>

#include "BAASGlobals.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASSystemUtil.h"

BAAS_NAMESPACE_BEGIN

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
    : logger(BAASGlobalLogger),
      ldplayer_install_path(installPath),
      serial("127.0.0.1:5555")
{
    init_dll();
}

BAASLdopengl::BAASLdopengl(BAASConnection* connection)
    : logger(connection->get_logger()),
      ldplayer_install_path(connection->emulator_folder_path()),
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
    if (logger != nullptr) {
        logger->BAASInfo("LDPlayer instance id : " + std::to_string(instance_id));
    }

    if (instance_id == -1) {
        if (logger != nullptr) {
            logger->BAASError("Invalid LDPlayer serial");
        }
        throw LDOpenGLError("serial not valid");
    }

    const std::filesystem::path console_exe = std::filesystem::path(ldplayer_install_path) / "ldconsole.exe";
    if (!std::filesystem::exists(console_exe)) {
        if (logger != nullptr) {
            logger->BAASError("ldconsole.exe not found in " + ldplayer_install_path);
        }
        throw LDOpenGLError("ldconsole.exe not found");
    }

    const std::string cmd = "\"" + console_exe.string() + "\" list2";
    const std::string ret = BAASSystemUtil::executeCommandAndGetOutput(cmd);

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
            if (logger != nullptr) {
                logger->BAASInfo("LDPlayer instance found : " + std::to_string(emu_info.index));
                logger->BAASInfo(
                        "Resolution : " + std::to_string(emu_info.width) + "x" + std::to_string(emu_info.height)
                );
                logger->BAASInfo("PID : " + std::to_string(emu_info.playerPid));
            }
            return;
        } catch (const std::exception&) {
            continue;
        }
    }

    if (logger != nullptr) {
        logger->BAASError("LDPlayer instance [" + std::to_string(instance_id) + "] not found");
    }
    throw LDOpenGLError("LDPlayer instance not found");
}

void BAASLdopengl::init_dll()
{
    const std::filesystem::path dll_path = std::filesystem::path(ldplayer_install_path) / "ldopengl64.dll";
    if (!std::filesystem::exists(dll_path)) {
        if (logger != nullptr) {
            logger->BAASError("ldopengl64.dll not found in " + ldplayer_install_path);
            logger->BAASInfo("ldopengl requires LDPlayer >= 9.0.75, please check your version");
        }
        throw LDOpenGLError("ldopengl64.dll not found");
    }
    hDllInst = LoadLibraryA(dll_path.string().c_str());
    if (hDllInst == nullptr) {
        if (logger != nullptr) {
            logger->BAASError("dll exists but LoadLibrary failed");
        }
        throw LDOpenGLError("Load ldopengl64.dll failed");
    }
    createShotInstance = reinterpret_cast<CreateShotInstance>(
            GetProcAddress(hDllInst, "CreateScreenShotInstance")
    );
    if (createShotInstance == nullptr) {
        FreeLibrary(hDllInst);
        hDllInst = nullptr;
        if (logger != nullptr) {
            logger->BAASError("GetProcAddress failed");
        }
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
        if (logger != nullptr) {
            logger->BAASError("LDOpenGL screenshot failed");
        }
        throw LDOpenGLError("screenshot failed");
    }

    cv::Mat raw(resolution.first, resolution.second, CV_8UC3, static_cast<unsigned char*>(ptr));
    cv::flip(raw, image, 0);
}

BAAS_NAMESPACE_END

#endif // _WIN32
