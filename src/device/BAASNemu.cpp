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
#include <limits>
#include <new>
#include <thread>

#include "BAASGlobals.h"
#include "device/NemuPixelConvert.h"
#include "device/utils.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASWaitTimer.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.nemu");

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
    if (connection == nullptr) {
        throw NemuIpcError("BAASNemu::get_instance received null connection");
    }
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
    : mumu_install_path(connection != nullptr ? connection->emulator_folder_path() : std::string()),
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
    : mumu_install_path(install_path),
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
    constexpr std::uint64_t kMaxRgbaPixels =
            static_cast<std::uint64_t>((std::numeric_limits<int>::max)()) / 4ULL;
    const std::uint64_t pixel_count =
            static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    if (pixel_count > kMaxRgbaPixels) {
        throw NemuIpcError("Nemu resolution exceeds RGBA buffer size limit");
    }
    const std::size_t required = static_cast<std::size_t>(pixel_count * 4ULL);
    pixels_->resize(required);
}

void BAASNemu::connect_locked()
{
    if (connection_id > 0) {
        return;
    }
    connection_id = lib_->nemu_connect(w_mumu_install_path_.c_str(), instance_id);
    if (connection_id <= 0) {
        BAAS_LOG_ERROR(kLog, "nemu.connect_failed", "instance_id", instance_id);
        connection_id = -1;
        throw NemuIpcError("Nemu connect failed");
    }
    if (get_resolution_locked(connection_id, display_id, resolution) != 0) {
        BAAS_LOG_ERROR(kLog, "nemu.get_resolution_failed", "conn_id", connection_id);
        lib_->nemu_disconnect(connection_id);
        connection_id = -1;
        throw NemuIpcError("Nemu get display resolution failed");
    }
    ensure_pixel_capacity_locked(resolution.first, resolution.second);
    BAAS_LOG_INFO(
            kLog,
            "nemu.connected",
            "mumu_path",
            mumu_install_path,
            "display_id",
            display_id,
            "conn_id",
            connection_id,
            "width",
            resolution.first,
            "height",
            resolution.second
    );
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
    BAAS_LOG_INFO(kLog, "nemu.disconnected", "conn_id", old_id);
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
                BAAS_LOG_INFO(
                        kLog,
                        "nemu.resolution_changed",
                        "old_w",
                        resolution.first,
                        "old_h",
                        resolution.second,
                        "new_w",
                        refreshed_res.first,
                        "new_h",
                        refreshed_res.second
                );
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
        BAAS_LOG_WARN(kLog, "nemu.capture_failed_reconnecting", "rc", rc);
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
        BAAS_LOG_ERROR(kLog, "nemu.capture_failed", "rc", rc, "width", cap_w, "height", cap_h);
        throw NemuIpcError("Nemu capture display failed");
    }

    constexpr std::uint64_t kMaxRgbaPixels =
            static_cast<std::uint64_t>((std::numeric_limits<int>::max)()) / 4ULL;
    const std::uint64_t initial_pixels =
            static_cast<std::uint64_t>(cap_w) * static_cast<std::uint64_t>(cap_h);
    if (initial_pixels > kMaxRgbaPixels) {
        throw NemuIpcError("Nemu capture display returned oversized dimensions");
    }
    const std::size_t required_bytes = static_cast<std::size_t>(initial_pixels * 4ULL);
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
        if (cap_w <= 0 || cap_h <= 0) {
            throw NemuIpcError("Nemu capture display returned invalid dimensions after buffer resize");
        }
        const std::uint64_t retry_pixels =
                static_cast<std::uint64_t>(cap_w) * static_cast<std::uint64_t>(cap_h);
        if (retry_pixels > kMaxRgbaPixels ||
            static_cast<std::size_t>(retry_pixels * 4ULL) > pixels_->size()) {
            throw NemuIpcError("Nemu capture display exceeded allocated pixel buffer after resize");
        }
        resolution = {cap_w, cap_h};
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
    if (lib_ == nullptr || lib_->nemu_capture_display == nullptr ||
        target_connection_id <= 0 || target_display_id < 0) {
        return -1;
    }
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
    struct TouchUpGuard {
        const BAASNemu* owner = nullptr;
        bool active = false;

        ~TouchUpGuard() noexcept
        {
            if (active && owner != nullptr) {
                try {
                    owner->up_locked();
                } catch (...) {
                }
            }
        }
    };

    constexpr double kMaxHoldDurationSec = 600.0;
    std::chrono::nanoseconds wait_ns(0);
    if (std::isfinite(duration) && duration > 0.0) {
        const double clamped_sec = (std::min)(duration, kMaxHoldDurationSec);
        wait_ns = std::chrono::nanoseconds(static_cast<long long>(std::llround(clamped_sec * 1e9)));
    }

    BAASWaitTimer timer;
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    TouchUpGuard touch_guard{this, false};
    down_locked(x, y);
    touch_guard.active = true;
    if (wait_ns.count() > 0) {
        timer.wait_until(std::chrono::steady_clock::now() + wait_ns);
    }
    touch_guard.active = false;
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
    struct TouchUpGuard {
        const BAASNemu* owner = nullptr;
        bool active = false;

        ~TouchUpGuard() noexcept
        {
            if (active && owner != nullptr) {
                try {
                    owner->up_locked();
                } catch (...) {
                }
            }
        }
    };

    const int clamped_step_len = (std::max)(1, step_len);
    const int dis_sq = squared_distance(start_x, start_y, end_x, end_y);
    const int step_num = (dis_sq < clamped_step_len * clamped_step_len)
            ? 1
            : (std::max)(1, static_cast<int>(std::ceil(
                    std::sqrt(static_cast<double>(dis_sq)) / static_cast<double>(clamped_step_len))));
    const double dx = static_cast<double>(end_x - start_x) / static_cast<double>(step_num);
    const double dy = static_cast<double>(end_y - start_y) / static_cast<double>(step_num);
    constexpr double kMaxStepDurationSec = 60.0;
    std::chrono::nanoseconds step_ns(0);
    if (std::isfinite(step_duration) && step_duration > 0.0) {
        const double clamped_sec = (std::min)(step_duration, kMaxStepDurationSec);
        step_ns = std::chrono::nanoseconds(static_cast<long long>(std::llround(clamped_sec * 1e9)));
    }

    BAASWaitTimer timer;
    std::lock_guard<std::mutex> lock(ipc_mtx_);
    auto next_deadline = std::chrono::steady_clock::now();
    TouchUpGuard touch_guard{this, false};
    down_locked(start_x, start_y);
    touch_guard.active = true;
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
    touch_guard.active = false;
    up_locked();
}

bool BAASNemu::validate_touch_target(
        int target_connection_id,
        int target_display_id,
        int x,
        int y,
        std::pair<int, int> target_resolution,
        int finger_id
) noexcept
{
    if (target_connection_id <= 0 || target_display_id < 0) {
        return false;
    }
    if (finger_id < 0 || finger_id >= kMaxTouchContacts) {
        return false;
    }
    if (x < 0 || y < 0) {
        return false;
    }
    if (target_resolution.first > 0 && target_resolution.second > 0) {
        if (x >= target_resolution.first || y >= target_resolution.second) {
            return false;
        }
    }
    return true;
}

void BAASNemu::down_locked(
        int x,
        int y
) const
{
    if (lib_ == nullptr || lib_->nemu_input_event_touch_down == nullptr) {
        throw NemuIpcError("nemu_input_event_touch_down symbol is not initialized");
    }
    if (!validate_touch_target(connection_id, display_id, x, y, resolution, 0)) {
        throw NemuIpcError(
                "Invalid Nemu touch_down target (conn_id=" + std::to_string(connection_id) +
                ", display_id=" + std::to_string(display_id) +
                ", x=" + std::to_string(x) +
                ", y=" + std::to_string(y) +
                ", resolution=" + std::to_string(resolution.first) + "x" + std::to_string(resolution.second) + ")"
        );
    }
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
    if (lib_ == nullptr || lib_->nemu_input_event_touch_up == nullptr) {
        throw NemuIpcError("nemu_input_event_touch_up symbol is not initialized");
    }
    if (connection_id <= 0 || display_id < 0) {
        throw NemuIpcError("Invalid Nemu touch_up state (not connected or invalid display_id)");
    }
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
        BAAS_LOG_ERROR(kLog, "nemu.get_resolution_failed", "conn_id", connection_id);
        throw NemuIpcError("Nemu get display resolution failed");
    }
    if (new_resolution != resolution) {
        BAAS_LOG_INFO(
                kLog,
                "nemu.resolution_changed",
                "old_w",
                resolution.first,
                "old_h",
                resolution.second,
                "new_w",
                new_resolution.first,
                "new_h",
                new_resolution.second
        );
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
        const DWORD load_err = GetLastError();
        BAAS_LOG_ERROR(
                kLog,
                "nemu.dll_load_failed",
                "path",
                wstring_to_utf8(w_full),
                "win32_error",
                static_cast<std::uint64_t>(load_err)
        );
    }

    if (lib_->handle == nullptr) {
        std::string joined_paths;
        BAASStringUtil::stringJoin(tried_paths, "; ", joined_paths);
        BAAS_LOG_ERROR(kLog, "nemu.dll_not_found", "tried_paths", joined_paths);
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
        BAAS_LOG_ERROR(kLog, "nemu.dll_missing_exports");
        throw NemuIpcError("Nemu ipc dll is missing required exported symbols");
    }
}

BAAS_NAMESPACE_END

#endif // _WIN32
