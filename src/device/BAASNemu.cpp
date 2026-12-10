#include "device/BAASNemu.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <new>
#include <thread>

#include "BAASGlobals.h"
#include "device/NemuPixelConvert.h"
#include "device/utils.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

using nemuConnect = int (*)(
        const wchar_t*,
        int
);
using nemuDisconnect = void (*)(int);
using nemuCaptureDisplay = int (*)(
        int,
        unsigned int,
        int,
        int*,
        int*,
        unsigned char*
);
using nemuInputText = int (*)(
        int,
        int,
        const char*
);
using nemuInputEventTouchDown = int (*)(
        int,
        int,
        int,
        int
);
using nemuInputEventTouchUp = int (*)(
        int,
        int
);
using nemuInputEventKeyDown = int (*)(
        int,
        int,
        int
);
using nemuInputEventKeyUp = int (*)(
        int,
        int,
        int
);

class HighResWaitTimer {
public:
    HighResWaitTimer() noexcept
    {
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
        timer_ = CreateWaitableTimerExW(
                nullptr,
                nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                TIMER_ALL_ACCESS
        );
#endif
    }

    ~HighResWaitTimer() noexcept
    {
        if (timer_ != nullptr) {
            CloseHandle(timer_);
            timer_ = nullptr;
        }
    }

    HighResWaitTimer(const HighResWaitTimer&) = delete;
    HighResWaitTimer& operator=(const HighResWaitTimer&) = delete;

    void wait_until(std::chrono::steady_clock::time_point deadline) const
    {
        const auto now = std::chrono::steady_clock::now();
        if (deadline <= now) {
            return;
        }
        if (timer_ == nullptr) {
            std::this_thread::sleep_until(deadline);
            return;
        }
        const auto remaining_ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
        const LONGLONG ticks_100ns = (std::max)(LONGLONG(1), static_cast<LONGLONG>(remaining_ns / 100LL));
        LARGE_INTEGER due_time;
        due_time.QuadPart = -ticks_100ns;
        if (SetWaitableTimer(timer_, &due_time, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer_, INFINITE);
            return;
        }
        std::this_thread::sleep_until(deadline);
    }

private:
    HANDLE timer_ = nullptr;
};

[[nodiscard]] std::wstring utf8_to_wstring(const std::string& input)
{
    std::wstring out;
    BAASStringUtil::str2wstr(input, out);
    return out;
}

[[nodiscard]] std::string wstring_to_utf8(const std::wstring& input)
{
    std::string out;
    BAASStringUtil::wstr2str(input, out);
    return out;
}

[[nodiscard]] std::wstring normalize_install_wpath(const std::string& install_path)
{
    std::wstring wpath = utf8_to_wstring(install_path);
    if (wpath.empty()) {
        return wpath;
    }
    std::error_code ec;
    const std::filesystem::path normalized = std::filesystem::weakly_canonical(std::filesystem::path(wpath), ec);
    std::wstring result = ec ? std::filesystem::path(wpath).lexically_normal().wstring() : normalized.wstring();
    while (result.size() > 3 && (result.back() == L'\\' || result.back() == L'/')) {
        result.pop_back();
    }
    return result;
}

} // namespace

struct BAASNemu::AlignedByteBuffer {
    struct AlignedDeleter {
        void operator()(std::uint8_t* ptr) const noexcept
        {
            ::operator delete[](ptr, std::align_val_t{64});
        }
    };

    std::unique_ptr<std::uint8_t[], AlignedDeleter> ptr;
    std::size_t logical_size = 0;
    std::size_t capacity = 0;

    void resize(std::size_t new_size)
    {
        if (new_size > capacity) {
            const std::size_t alloc_size = ((new_size + 63ULL) / 64ULL) * 64ULL;
            auto* raw = static_cast<std::uint8_t*>(::operator new[](alloc_size, std::align_val_t{64}));
            ptr.reset(raw);
            capacity = alloc_size;
        }
        logical_size = new_size;
    }

    [[nodiscard]] std::uint8_t* data() noexcept
    {
        return ptr.get();
    }

    [[nodiscard]] const std::uint8_t* data() const noexcept
    {
        return ptr.get();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return logical_size;
    }
};

struct BAASNemu::NativeLibrary {
    HMODULE handle = nullptr;
    nemuConnect nemu_connect = nullptr;
    nemuDisconnect nemu_disconnect = nullptr;
    nemuCaptureDisplay nemu_capture_display = nullptr;
    nemuInputText nemu_input_text = nullptr;
    nemuInputEventTouchDown nemu_input_event_touch_down = nullptr;
    nemuInputEventTouchUp nemu_input_event_touch_up = nullptr;
    nemuInputEventKeyDown nemu_input_event_key_down = nullptr;
    nemuInputEventKeyUp nemu_input_event_key_up = nullptr;

    ~NativeLibrary() noexcept
    {
        if (handle != nullptr) {
            FreeLibrary(handle);
            handle = nullptr;
        }
    }
};

std::mutex BAASNemu::connections_mutex;
std::map<BAASNemu::InstanceKey, std::weak_ptr<BAASNemu>> BAASNemu::connections;

const std::vector<std::wstring> BAASNemu::nemu_possible_dll_path = {
    L"shell/sdk/external_renderer_ipc.dll",
    L"nx_device/12.0/shell/sdk/external_renderer_ipc.dll",
    L"nx_device/15.0/shell/sdk/external_renderer_ipc.dll",
};

BAASNemu::InstanceKey BAASNemu::make_instance_key(
        const std::string& install_path,
        int id
)
{
    std::wstring key_path = normalize_install_wpath(install_path);
    std::transform(key_path.begin(), key_path.end(), key_path.begin(), [](wchar_t ch) {
        return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
    });
    return {std::move(key_path), id};
}

std::shared_ptr<BAASNemu> BAASNemu::get_instance(BAASConnection* connection)
{
    const std::string mm_path = connection->emulator_folder_path();
    const int id = MuMu_serial2instance_id(connection->get_serial());
    const InstanceKey key = make_instance_key(mm_path, id);

    {
        std::lock_guard<std::mutex> lock(connections_mutex);
        auto it = connections.find(key);
        if (it != connections.end()) {
            if (auto existing = it->second.lock()) {
                return existing;
            }
            connections.erase(it);
        }
    }

    auto created = std::make_shared<BAASNemu>(connection);

    {
        std::lock_guard<std::mutex> lock(connections_mutex);
        auto it = connections.find(key);
        if (it != connections.end()) {
            if (auto existing = it->second.lock()) {
                return existing;
            }
        }
        connections[key] = created;
    }
    return created;
}

BAASNemu::BAASNemu(BAASConnection* connection)
    : logger(connection != nullptr ? connection->get_logger() : BAASGlobalLogger),
      mumu_install_path(connection != nullptr ? connection->emulator_folder_path() : std::string()),
      w_mumu_install_path_(utf8_to_wstring(mumu_install_path)),
      instance_id(connection != nullptr ? MuMu_serial2instance_id(connection->get_serial()) : -1),
      display_id(0),
      pixels_(std::make_unique<AlignedByteBuffer>()),
      lib_(std::make_unique<NativeLibrary>())
{
    if (instance_id < 0) {
        throw NemuIpcError("Invalid MuMu instance id derived from serial");
    }
    init_dll();
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    connect_locked();
}

BAASNemu::BAASNemu(const std::string& install_path)
    : logger(BAASGlobalLogger),
      mumu_install_path(install_path),
      w_mumu_install_path_(utf8_to_wstring(install_path)),
      instance_id(0),
      display_id(0),
      pixels_(std::make_unique<AlignedByteBuffer>()),
      lib_(std::make_unique<NativeLibrary>())
{
    init_dll();
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    connect_locked();
}

BAASNemu::~BAASNemu()
{
    {
        std::lock_guard<std::mutex> lock(ipc_mtx_);
        disconnect_locked();
    }

    const InstanceKey key = make_instance_key(mumu_install_path, instance_id);
    std::lock_guard<std::mutex> lock(connections_mutex);
    auto it = connections.find(key);
    if (it != connections.end() && it->second.expired()) {
        connections.erase(it);
    }
}

void BAASNemu::ensure_pixel_capacity_locked(
        int width,
        int height
)
{
    if (width <= 0 || height <= 0) {
        throw NemuIpcError("Invalid Nemu resolution: " + std::to_string(width) + "x" + std::to_string(height));
    }
    const std::size_t required =
            static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4ULL;
    pixels_->resize(required);
}

void BAASNemu::connect_locked()
{
    if (connection_id > 0) {
        return;
    }
    connection_id = lib_->nemu_connect(w_mumu_install_path_.c_str(), instance_id);
    if (connection_id <= 0) {
        if (logger != nullptr) {
            logger->BAASError("Nemu connect failed");
        }
        connection_id = -1;
        throw NemuIpcError("Nemu connect failed");
    }
    if (get_resolution_locked(connection_id, display_id, resolution) != 0) {
        if (logger != nullptr) {
            logger->BAASError("Nemu get display resolution failed.");
        }
        lib_->nemu_disconnect(connection_id);
        connection_id = -1;
        throw NemuIpcError("Nemu get display resolution failed");
    }
    ensure_pixel_capacity_locked(resolution.first, resolution.second);
    if (logger != nullptr) {
        const std::vector<std::string> msg = {
                "Nemu connected :   {",
                "                   MuMuPath:\t" + mumu_install_path,
                "                   DisplayID:\t" + std::to_string(display_id),
                "                   ConnID:   \t" + std::to_string(connection_id),
                "                   Resolution:\t" + std::to_string(resolution.first) + "x" +
                        std::to_string(resolution.second),
                "                   }"
        };
        logger->BAASInfo(msg);
    }
}

void BAASNemu::connect()
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    connect_locked();
}

void BAASNemu::disconnect_locked()
{
    if (connection_id <= 0) {
        return;
    }
    const int old_id = connection_id;
    connection_id = -1;
    if (lib_ != nullptr && lib_->nemu_disconnect != nullptr) {
        lib_->nemu_disconnect(old_id);
    }
    if (logger != nullptr) {
        logger->BAASInfo("Nemu connection [ " + std::to_string(old_id) + " ] disconnected.");
    }
}

void BAASNemu::disconnect()
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    disconnect_locked();
}

void BAASNemu::reconnect_locked()
{
    disconnect_locked();
    connect_locked();
}

void BAASNemu::reconnect()
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    reconnect_locked();
}

void BAASNemu::screenshot_into(cv::Mat& dst_bgr)
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    if (connection_id <= 0) {
        connect_locked();
    }

    int cap_w = resolution.first;
    int cap_h = resolution.second;
    int rc = lib_->nemu_capture_display(
            connection_id,
            static_cast<unsigned int>(display_id),
            static_cast<int>(pixels_->size()),
            &cap_w,
            &cap_h,
            pixels_->data()
    );

    if (rc != 0) {
        // Cold-path recovery 1: re-query resolution in case display size changed.
        std::pair<int, int> refreshed_res = {0, 0};
        if (get_resolution_locked(connection_id, display_id, refreshed_res) == 0 &&
            refreshed_res.first > 0 && refreshed_res.second > 0) {
            if (refreshed_res != resolution) {
                if (logger != nullptr) {
                    logger->BAASInfo(
                            "Resolution changed : " + std::to_string(resolution.first) + "x" +
                            std::to_string(resolution.second) + " -> " + std::to_string(refreshed_res.first) + "x" +
                            std::to_string(refreshed_res.second)
                    );
                }
                resolution = refreshed_res;
                ensure_pixel_capacity_locked(resolution.first, resolution.second);
            }
            cap_w = resolution.first;
            cap_h = resolution.second;
            rc = lib_->nemu_capture_display(
                    connection_id,
                    static_cast<unsigned int>(display_id),
                    static_cast<int>(pixels_->size()),
                    &cap_w,
                    &cap_h,
                    pixels_->data()
            );
        }
    }

    if (rc != 0) {
        // Cold-path recovery 2: reconnect once on transient IPC disconnect.
        if (logger != nullptr) {
            logger->BAASWarn("Nemu capture display failed (rc=" + std::to_string(rc) + "), reconnecting once.");
        }
        reconnect_locked();
        cap_w = resolution.first;
        cap_h = resolution.second;
        rc = lib_->nemu_capture_display(
                connection_id,
                static_cast<unsigned int>(display_id),
                static_cast<int>(pixels_->size()),
                &cap_w,
                &cap_h,
                pixels_->data()
        );
    }

    if (rc != 0 || cap_w <= 0 || cap_h <= 0) {
        BAASLogger* active_logger = logger != nullptr ? logger : BAASGlobalLogger;
        if (active_logger != nullptr) {
            active_logger->BAASError("Nemu capture display failed");
        }
        throw NemuIpcError("Nemu capture display failed");
    }

    const std::size_t required_bytes =
            static_cast<std::size_t>(cap_w) * static_cast<std::size_t>(cap_h) * 4ULL;
    if (required_bytes > pixels_->size()) {
        resolution = {cap_w, cap_h};
        ensure_pixel_capacity_locked(cap_w, cap_h);
        if (lib_->nemu_capture_display(
                    connection_id,
                    static_cast<unsigned int>(display_id),
                    static_cast<int>(pixels_->size()),
                    &cap_w,
                    &cap_h,
                    pixels_->data()
            ) != 0) {
            throw NemuIpcError("Nemu capture display failed after buffer resize");
        }
    } else if (cap_w != resolution.first || cap_h != resolution.second) {
        resolution = {cap_w, cap_h};
    }

    rgba_bottom_up_to_bgr_top_down(pixels_->data(), cap_w, cap_h, dst_bgr);
}

void BAASNemu::screenshot(cv::Mat& image)
{
    screenshot_into(image);
}

int BAASNemu::get_resolution_locked(
        int target_connection_id,
        int target_display_id,
        std::pair<int, int>& out_resolution
) const
{
    return lib_->nemu_capture_display(
            target_connection_id,
            static_cast<unsigned int>(target_display_id),
            0,
            &out_resolution.first,
            &out_resolution.second,
            nullptr
    );
}

int BAASNemu::get_resolution(
        int target_connection_id,
        int target_display_id,
        std::pair<int, int>& out_resolution
)
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    return get_resolution_locked(target_connection_id, target_display_id, out_resolution);
}

void BAASNemu::click(
        int x,
        int y
)
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    down_locked(x, y);
    up_locked();
}

void BAASNemu::click(BAASPoint point)
{
    click(point.x, point.y);
}

void BAASNemu::long_click(
        int x,
        int y,
        double duration
)
{
    HighResWaitTimer timer;
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    down_locked(x, y);
    if (duration > 0.0) {
        const auto wait_ns = std::chrono::nanoseconds(static_cast<long long>(duration * 1e9));
        timer.wait_until(std::chrono::steady_clock::now() + wait_ns);
    }
    up_locked();
}

void BAASNemu::long_click(
        BAASPoint point,
        double duration
)
{
    long_click(point.x, point.y, duration);
}

void BAASNemu::swipe(
        int start_x,
        int start_y,
        int end_x,
        int end_y,
        int step_len,
        double step_duration
)
{
    const int clamped_step_len = (std::max)(1, step_len);
    const int dis_sq = squared_distance(start_x, start_y, end_x, end_y);
    const int step_num = (dis_sq < clamped_step_len * clamped_step_len)
            ? 1
            : (std::max)(1, static_cast<int>(std::ceil(
                    std::sqrt(static_cast<double>(dis_sq)) / static_cast<double>(clamped_step_len))));
    const double dx = static_cast<double>(end_x - start_x) / static_cast<double>(step_num);
    const double dy = static_cast<double>(end_y - start_y) / static_cast<double>(step_num);
    const auto step_ns = step_duration > 0.0
            ? std::chrono::nanoseconds(static_cast<long long>(step_duration * 1e9))
            : std::chrono::nanoseconds(0);

    HighResWaitTimer timer;
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    auto next_deadline = std::chrono::steady_clock::now();
    down_locked(start_x, start_y);
    for (int i = 1; i <= step_num; ++i) {
        if (step_ns.count() > 0) {
            next_deadline += step_ns;
            timer.wait_until(next_deadline);
        }
        const int px = (i == step_num)
                ? end_x
                : (start_x + static_cast<int>(std::lround(static_cast<double>(i) * dx)));
        const int py = (i == step_num)
                ? end_y
                : (start_y + static_cast<int>(std::lround(static_cast<double>(i) * dy)));
        down_locked(px, py);
    }
    up_locked();
}

void BAASNemu::down_locked(
        int x,
        int y
) const
{
    if (lib_->nemu_input_event_touch_down(connection_id, display_id, x, y) != 0) {
        throw NemuIpcError("nemu_input_event_touch_down failed");
    }
}

void BAASNemu::down(
        int x,
        int y
)
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    down_locked(x, y);
}

void BAASNemu::down(BAASPoint point)
{
    down(point.x, point.y);
}

void BAASNemu::up_locked() const
{
    if (lib_->nemu_input_event_touch_up(connection_id, display_id) != 0) {
        throw NemuIpcError("nemu_input_event_touch_up failed");
    }
}

void BAASNemu::up()
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    up_locked();
}

void BAASNemu::update_resolution()
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    std::pair<int, int> new_resolution = {0, 0};
    if (get_resolution_locked(connection_id, display_id, new_resolution) != 0) {
        if (logger != nullptr) {
            logger->BAASError("Nemu get display resolution failed.");
        }
        throw NemuIpcError("Nemu get display resolution failed");
    }
    if (new_resolution != resolution) {
        if (logger != nullptr) {
            logger->BAASInfo(
                    "Resolution changed : " + std::to_string(resolution.first) + "x" +
                    std::to_string(resolution.second) + " -> " + std::to_string(new_resolution.first) + "x" +
                    std::to_string(new_resolution.second)
            );
        }
        resolution = new_resolution;
        ensure_pixel_capacity_locked(resolution.first, resolution.second);
    }
}

std::pair<int, int> BAASNemu::get_screen_resolution() const
{
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    return resolution;
}

void BAASNemu::init_dll()
{
    const std::filesystem::path base_dir(w_mumu_install_path_);
    std::vector<std::filesystem::path> candidates;
    candidates.reserve(nemu_possible_dll_path.size() + 4);
    for (const auto& rel : nemu_possible_dll_path) {
        candidates.push_back(base_dir / rel);
    }

    // Also scan nx_device/<ver>/shell/sdk/external_renderer_ipc.dll for newer MuMu Android versions.
    const std::filesystem::path nx_device_dir = base_dir / L"nx_device";
    std::error_code ec;
    if (std::filesystem::exists(nx_device_dir, ec) && std::filesystem::is_directory(nx_device_dir, ec)) {
        std::vector<std::filesystem::path> dynamic_candidates;
        for (const auto& entry : std::filesystem::directory_iterator(nx_device_dir, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::filesystem::path dll = entry.path() / L"shell" / L"sdk" / L"external_renderer_ipc.dll";
            if (std::find(candidates.begin(), candidates.end(), dll) == candidates.end()) {
                dynamic_candidates.push_back(dll);
            }
        }
        std::sort(dynamic_candidates.begin(), dynamic_candidates.end(), std::greater<std::filesystem::path>());
        for (auto& p : dynamic_candidates) {
            candidates.push_back(std::move(p));
        }
    }

    std::vector<std::string> tried_paths;
    tried_paths.reserve(candidates.size());
    for (const auto& dll_path : candidates) {
        const std::wstring w_full = dll_path.wstring();
        tried_paths.push_back(wstring_to_utf8(w_full));
        if (!std::filesystem::exists(dll_path, ec)) {
            continue;
        }
        HMODULE loaded = LoadLibraryExW(
                w_full.c_str(),
                nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
        );
        if (loaded == nullptr) {
            loaded = LoadLibraryW(w_full.c_str());
        }
        if (loaded != nullptr) {
            lib_->handle = loaded;
            break;
        }
        if (logger != nullptr) {
            logger->BAASError(
                    "ipc_dll = " + wstring_to_utf8(w_full) +
                    " exists but cannot be loaded (GetLastError=" + std::to_string(GetLastError()) + ")."
            );
        }
    }

    if (lib_->handle == nullptr) {
        if (logger != nullptr) {
            logger->BAASError("NemuIpc requires MuMu12 version >= 3.8.13, please check your version.");
            logger->BAASError(tried_paths);
        }
        throw NemuIpcError(
                "Nemu dll not found, please check your MuMu Player 12/15 version and install path in BAAS settings"
        );
    }

    lib_->nemu_connect = reinterpret_cast<nemuConnect>(GetProcAddress(lib_->handle, "nemu_connect"));
    lib_->nemu_disconnect = reinterpret_cast<nemuDisconnect>(GetProcAddress(lib_->handle, "nemu_disconnect"));
    lib_->nemu_capture_display =
            reinterpret_cast<nemuCaptureDisplay>(GetProcAddress(lib_->handle, "nemu_capture_display"));
    lib_->nemu_input_text = reinterpret_cast<nemuInputText>(GetProcAddress(lib_->handle, "nemu_input_text"));
    lib_->nemu_input_event_touch_down =
            reinterpret_cast<nemuInputEventTouchDown>(GetProcAddress(lib_->handle, "nemu_input_event_touch_down"));
    lib_->nemu_input_event_touch_up =
            reinterpret_cast<nemuInputEventTouchUp>(GetProcAddress(lib_->handle, "nemu_input_event_touch_up"));
    lib_->nemu_input_event_key_down =
            reinterpret_cast<nemuInputEventKeyDown>(GetProcAddress(lib_->handle, "nemu_input_event_key_down"));
    lib_->nemu_input_event_key_up =
            reinterpret_cast<nemuInputEventKeyUp>(GetProcAddress(lib_->handle, "nemu_input_event_key_up"));

    if (lib_->nemu_connect == nullptr ||
        lib_->nemu_disconnect == nullptr ||
        lib_->nemu_capture_display == nullptr ||
        lib_->nemu_input_event_touch_down == nullptr ||
        lib_->nemu_input_event_touch_up == nullptr) {
        if (logger != nullptr) {
            logger->BAASError("Nemu ipc dll is missing required exported symbols.");
        }
        throw NemuIpcError("Nemu ipc dll is missing required exported symbols");
    }
}

BAAS_NAMESPACE_END

#endif // _WIN32
