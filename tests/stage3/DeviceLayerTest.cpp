#include "ScreenshotFrame.h"
#include "device/BAASAdbUtils.h"
#include "device/BAASConnection.h"
#include "device/BAASConnectionAttr.h"
#ifdef _WIN32
#include "device/BAASLdopengl.h"
#include "device/BAASNemu.h"
#endif
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
#include "device/BAASScrcpyClient.h"
#endif
#include "device/NemuPixelConvert.h"
#include "device/control/BAASControl.h"
#include "device/control/BaseControl.h"
#include "device/screenshot/AdbScreenshot.h"
#include "device/screenshot/BAASPacedFrameStream.h"
#include "device/screenshot/BAASScreenshot.h"
#include "device/screenshot/BaseScreenshot.h"
#include "device/utils.h"

#if defined(BAAS_CPP_BAAS_H_) || defined(BAAS_BAAS_H_)
#error "Device headers must never transitively include BAAS.h!"
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/core/utility.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASSocket.h"
#include "RuntimePaths.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASSystemUtil.h"
#include "utils/BAASTextUtil.h"

using baas::BAASConnection;
using baas::BAASConnectionAttr;
using baas::BAASControl;
using baas::BAASPoint;
using baas::BAASRectangle;
using baas::BAASScreenshot;
using baas::BAASUserConfig;
using baas::BaseControl;
using baas::BaseScreenshot;
using baas::DeviceConnectConfig;
using baas::FramePool;
using baas::RequestHumanTakeOver;
using baas::ScreenshotFrame;

namespace {

void require_true(
        bool cond,
        const std::string& msg
)
{
    if (!cond) {
        throw std::runtime_error("DeviceLayerTest assertion failed: " + msg);
    }
}

struct ScopedTempDir {
    std::filesystem::path dir;

    explicit ScopedTempDir(const std::string& tag)
    {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() / ("baas_stage3_" + tag + "_" + std::to_string(tick));
        std::filesystem::create_directories(dir);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct BackendCounters {
    std::atomic<int> init_calls{0};
    std::atomic<int> exit_calls{0};
    std::atomic<int> destructor_calls{0};
    std::atomic<int> action_calls{0};
};

class FakeScreenshot final : public BaseScreenshot {
public:
    FakeScreenshot(
            BackendCounters& counters,
            int width,
            int height
    )
        : BaseScreenshot(nullptr),
          counters_(counters),
          width_(width),
          height_(height)
    {
    }

    ~FakeScreenshot() override
    {
        counters_.destructor_calls.fetch_add(1, std::memory_order_relaxed);
    }

    void init() override
    {
        counters_.init_calls.fetch_add(1, std::memory_order_relaxed);
    }

    ScreenshotFrame capture(
            FramePool& native_pool,
            const std::shared_ptr<FramePool>& canonical_pool,
            std::uint64_t frame_id
    ) override
    {
        const int seq = counters_.action_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        cv::Mat slot = native_pool.acquire(height_, width_, CV_8UC3);
        slot.setTo(cv::Scalar(seq % 251, (seq * 3) % 251, (seq * 7) % 251));
        return ScreenshotFrame::from_published(
                native_pool.publish(std::move(slot)),
                frame_id,
                static_cast<long long>(seq),
                canonical_pool
        );
    }

    void screenshot(cv::Mat& img) override
    {
        counters_.action_calls.fetch_add(1, std::memory_order_relaxed);
        img = cv::Mat::zeros(height_, width_, CV_8UC3);
    }

    void exit() override
    {
        counters_.exit_calls.fetch_add(1, std::memory_order_relaxed);
    }

    bool is_lossy() override
    {
        return false;
    }

private:
    BackendCounters& counters_;
    int width_;
    int height_;
};

class FakeControl final : public BaseControl {
public:
    explicit FakeControl(BackendCounters& counters)
        : BaseControl(nullptr),
          counters_(counters)
    {
    }

    ~FakeControl() override
    {
        counters_.destructor_calls.fetch_add(1, std::memory_order_relaxed);
    }

    void init() override
    {
        counters_.init_calls.fetch_add(1, std::memory_order_relaxed);
    }

    void click(
            int x,
            int y
    ) override
    {
        last_x = x;
        last_y = y;
        counters_.action_calls.fetch_add(1, std::memory_order_relaxed);
    }

    void long_click(
            int x,
            int y,
            double duration
    ) override
    {
        (void)duration;
        last_x = x;
        last_y = y;
        counters_.action_calls.fetch_add(1, std::memory_order_relaxed);
    }

    void swipe(
            int x1,
            int y1,
            int x2,
            int y2,
            double duration
    ) override
    {
        (void)x1;
        (void)y1;
        (void)duration;
        last_x = x2;
        last_y = y2;
        counters_.action_calls.fetch_add(1, std::memory_order_relaxed);
    }

    void exit() override
    {
        counters_.exit_calls.fetch_add(1, std::memory_order_relaxed);
    }

    int last_x = 0;
    int last_y = 0;

private:
    BackendCounters& counters_;
};

void test_revise_serial_and_pair_helpers()
{
    require_true(
            BAASConnectionAttr::revise_serial_value("16384") == "127.0.0.1:16384",
            "pure port serial must revise to 127.0.0.1:<port> with colon"
    );
    require_true(
            BAASConnectionAttr::revise_serial_value(" 127。0，0,1：5555 ") == "127.0.0.1:5555",
            "full-width punctuation and spaces must normalize"
    );
    require_true(
            BAASConnectionAttr::revise_serial_value("12127.0.0.1:7555") == "127.0.0.1:7555",
            "12127.0.0.1 typo must normalize"
    );
    require_true(
            BAASConnectionAttr::revise_serial_value("auto127.0.0.1:16384") == "127.0.0.1:16384",
            "auto127.0.0.1 prefix typo must normalize"
    );
    require_true(
            BAASConnectionAttr::revise_serial_value("emulator-5554") == "emulator-5554",
            "emulator-5554 serial must remain unchanged"
    );
    require_true(
            BAASConnectionAttr::revise_serial_value("auto") == "auto",
            "auto serial must remain unchanged"
    );

    const auto ld_pair = BAASConnection::port_emu_pair_serial("127.0.0.1:5555");
    require_true(
            ld_pair.first == "127.0.0.1:5555" && ld_pair.second == "emulator-5554",
            "LDPlayer port_emu_pair_serial mismatch"
    );
    require_true(
            BAASConnectionAttr::LDPlayer_serial2instance_id("emulator-5556") == 1,
            "LDPlayer instance id calculation mismatch"
    );
    require_true(
            baas::MuMu_serial2instance_id("127.0.0.1:16384") == 0,
            "MuMu12 instance 0 exact port mismatch"
    );
    require_true(
            baas::MuMu_serial2instance_id("127.0.0.1:16386") == 0,
            "MuMu12 instance 0 +2 offset mismatch"
    );
    require_true(
            baas::MuMu_serial2instance_id("127.0.0.1:16414") == 1 &&
            baas::MuMu_serial2instance_id("127.0.0.1:16415") == 1 &&
            baas::MuMu_serial2instance_id("127.0.0.1:16416") == 1 &&
            baas::MuMu_serial2instance_id("127.0.0.1:16417") == 1 &&
            baas::MuMu_serial2instance_id("127.0.0.1:16418") == 1,
            "MuMu12 instance 1 +-2 port offset calculation mismatch"
    );
    require_true(
            baas::MuMu_serial2instance_id("127.0.0.1:16395") == -1,
            "MuMu12 out-of-range offset must return -1"
    );
}

void test_zero_disk_write_device_connect_config()
{
    ScopedTempDir temp("device_cfg");
    const std::filesystem::path cfg_file = temp.dir / "config.json";
    const std::string original_json =
            "{\n"
            "    \"emulator\": {\n"
            "        \"serial\": \"16384\",\n"
            "        \"package_name\": \"auto\",\n"
            "        \"server\": \"auto\",\n"
            "        \"language\": \"auto\",\n"
            "        \"emulator_folder_path\": \"C:/MuMuPlayer-12.0\"\n"
            "    }\n"
            "}\n";
    {
        std::ofstream ofs(cfg_file, std::ios::binary);
        ofs << original_json;
    }

    const BAASUserConfig user_cfg(cfg_file);
    const DeviceConnectConfig connect_cfg = DeviceConnectConfig::from_user_config(user_cfg);
    require_true(connect_cfg.serial == "16384", "DeviceConnectConfig must read raw serial");
    require_true(connect_cfg.package_name == "auto", "DeviceConnectConfig must preserve auto package_name");
    require_true(connect_cfg.language == "auto", "DeviceConnectConfig must preserve auto language");

    BAASConnectionAttr attr_from_ref(user_cfg);
    require_true(
            attr_from_ref.get_serial() == "127.0.0.1:16384",
            "BAASConnectionAttr must revise serial in memory"
    );
    require_true(attr_from_ref.is_mumu12_family(), "127.0.0.1:16384 must be detected as MuMu12 family");
    require_true(
            user_cfg.getString("/emulator/serial") == "16384",
            "BAASConnectionAttr must never mutate BAASUserConfig in memory"
    );

    BAASConnectionAttr attr_from_path(cfg_file.string());
    require_true(
            attr_from_path.get_serial() == "127.0.0.1:16384",
            "BAASConnectionAttr(cfg_path) must load stack-locally and revise serial"
    );

    std::ifstream ifs(cfg_file, std::ios::binary);
    const std::string after_json((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    require_true(
            after_json == original_json,
            "DeviceConnectConfig / BAASConnectionAttr must never modify config.json on disk"
    );
}

void test_polymorphic_raii_screenshot_and_control()
{
    // Direct polymorphic BaseScreenshot / BaseControl unique_ptr destruction check.
    BackendCounters poly_shot_counters;
    {
        std::unique_ptr<BaseScreenshot> base_shot =
                std::make_unique<FakeScreenshot>(poly_shot_counters, 1280, 720);
        base_shot->init();
        base_shot->exit();
    }
    require_true(
            poly_shot_counters.destructor_calls.load() == 1,
            "BaseScreenshot virtual destructor must run ~FakeScreenshot"
    );

    BackendCounters poly_ctrl_counters;
    {
        std::unique_ptr<BaseControl> base_ctrl = std::make_unique<FakeControl>(poly_ctrl_counters);
        base_ctrl->init();
        base_ctrl->exit();
    }
    require_true(
            poly_ctrl_counters.destructor_calls.load() == 1,
            "BaseControl virtual destructor must run ~FakeControl"
    );

    // BAASScreenshot RAII exit() on backend switch and destructor + 16:9 ratio tolerance.
    BackendCounters shot1_counters;
    BackendCounters shot2_counters;
    {
        BAASScreenshot wrapper(
                std::make_unique<FakeScreenshot>(shot1_counters, 1920, 1080),
                0.0
        );
        require_true(shot1_counters.init_calls.load() == 1, "BAASScreenshot must call init() once");
        const double ratio = wrapper.get_screen_ratio();
        require_true(std::abs(ratio - 1.5) < 1e-6, "1920x1080 screen ratio must equal 1.5");

        // Switching backend must call exit() and destroy previous backend.
        wrapper.set_backend(std::make_unique<FakeScreenshot>(shot2_counters, 1280, 720), true);
        require_true(shot1_counters.exit_calls.load() == 1, "switching backend must call exit() on previous");
        require_true(shot1_counters.destructor_calls.load() == 1, "previous backend must be destroyed");
        require_true(shot2_counters.init_calls.load() == 1, "new backend must be initialized");
    }
    require_true(shot2_counters.exit_calls.load() == 1, "~BAASScreenshot must call exit() once");
    require_true(shot2_counters.destructor_calls.load() == 1, "~BAASScreenshot must destroy active backend");

    // Non-16:9 resolution must throw RequestHumanTakeOver, and destructor must still exit cleanly.
    BackendCounters bad_ratio_counters;
    {
        BAASScreenshot bad_wrapper(
                std::make_unique<FakeScreenshot>(bad_ratio_counters, 1024, 768),
                0.0
        );
        bool threw_ratio = false;
        try {
            (void)bad_wrapper.get_screen_ratio();
        } catch (const RequestHumanTakeOver&) {
            threw_ratio = true;
        }
        require_true(threw_ratio, "4:3 resolution must throw RequestHumanTakeOver");
        bad_wrapper.exit();
        require_true(bad_ratio_counters.exit_calls.load() == 1, "explicit exit() must call backend exit() once");
    }
    require_true(
            bad_ratio_counters.exit_calls.load() == 1,
            "~BAASScreenshot after explicit exit() must not double-call exit()"
    );

    // BAASControl RAII exit() + coordinate scaling.
    BackendCounters ctrl_counters;
    {
        auto fake_ctrl = std::make_unique<FakeControl>(ctrl_counters);
        FakeControl* raw_ref = fake_ctrl.get();
        BAASControl ctrl_wrapper(std::move(fake_ctrl), 1.5);
        require_true(ctrl_counters.init_calls.load() == 1, "BAASControl must call init() once");
        ctrl_wrapper.click(100, 200, OFFSET_TYPE_NOCHANGE, 0, "unit_test");
        require_true(raw_ref->last_x == 150 && raw_ref->last_y == 300, "BAASControl must scale coordinates by ratio");
    }
    require_true(ctrl_counters.exit_calls.load() == 1, "~BAASControl must call exit() once");
    require_true(ctrl_counters.destructor_calls.load() == 1, "~BAASControl must destroy active backend");
}

void test_frame_pool_and_screenshot_frame_plan_b()
{
    // 1. FramePool recycling and immutability isolation when a previous frame is retained.
    BackendCounters pool_counters;
    BAASScreenshot wrapper(
            std::make_unique<FakeScreenshot>(pool_counters, 1280, 720),
            0.0
    );

    const std::uint8_t* first_data = nullptr;
    {
        ScreenshotFrame f1 = wrapper.immediate_capture();
        require_true(!f1.empty(), "f1 must not be empty");
        require_true(f1.is_canonical_1280(), "1280x720 frame must be marked already canonical");
        require_true(&f1.canonical_1280() == &f1.native(), "1280x720 canonical_1280 must be zero-copy identical to native");
        first_data = f1.native().data;
    }
    require_true(wrapper.native_pool().idle_count() == 1, "dropped frame must recycle into native_pool");

    ScreenshotFrame retained = wrapper.immediate_capture();
    require_true(retained.native().data == first_data, "sequential capture must reuse recycled buffer address");
    const cv::Vec3b retained_pixel = retained.native().at<cv::Vec3b>(10, 10);

    ScreenshotFrame next = wrapper.immediate_capture();
    require_true(next.native().data != retained.native().data, "live retained frame buffer must never be overwritten");
    require_true(retained.native().at<cv::Vec3b>(10, 10) == retained_pixel, "retained frame pixels must stay immutable");

    // 2. Plan B on 1920x1080: retain native original + thread-safe single lazy canonical_1280.
    auto canon_pool = std::make_shared<FramePool>(2);
    cv::Mat native_1080(1080, 1920, CV_8UC3, cv::Scalar(10, 20, 30));
    native_1080(cv::Rect(150, 300, 150, 150)).setTo(cv::Scalar(40, 120, 220));
    ScreenshotFrame hd_frame = ScreenshotFrame::from_unique_mat(std::move(native_1080), 42, 1000, canon_pool);

    require_true(!hd_frame.is_canonical_1280(), "1920x1080 frame must not be already canonical");
    require_true(hd_frame.native_width() == 1920 && hd_frame.native_height() == 1080, "native dimensions preserved");
    require_true(std::abs(hd_frame.screen_ratio() - 1.5) < 1e-6, "1080p screen_ratio must equal 1.5");

    const cv::Mat native_crop = hd_frame.crop_native_from_1280(BAASRectangle{100, 200, 200, 300});
    require_true(native_crop.cols == 150 && native_crop.rows == 150, "crop_native_from_1280 must scale 1280 ROI by 1.5");
    require_true(native_crop.at<cv::Vec3b>(0, 0) == cv::Vec3b(40, 120, 220), "native high-res crop pixel mismatch");

    // Concurrent calls to canonical_1280() must all observe the exact same lazily created 1280x720 Mat.
    constexpr int kWorkers = 8;
    std::vector<const std::uint8_t*> seen_ptrs(kWorkers, nullptr);
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    for (int i = 0; i < kWorkers; ++i) {
        workers.emplace_back([&, i]() {
            const cv::Mat& c = hd_frame.canonical_1280();
            if (c.cols == 1280 && c.rows == 720 && c.type() == CV_8UC3) {
                seen_ptrs[static_cast<std::size_t>(i)] = c.data;
            }
        });
    }
    for (auto& t : workers) {
        t.join();
    }
    require_true(seen_ptrs[0] != nullptr, "canonical_1280 must produce 1280x720 CV_8UC3");
    for (int i = 1; i < kWorkers; ++i) {
        require_true(seen_ptrs[static_cast<std::size_t>(i)] == seen_ptrs[0], "concurrent canonical_1280 pointers must match");
    }
    require_true(hd_frame.native().cols == 1920 && hd_frame.native().rows == 1080, "native image remains untouched");

    // 3. Frame outliving its FramePool must destroy safely via weak_ptr guard.
    ScreenshotFrame orphan;
    {
        FramePool ephemeral_pool(2);
        cv::Mat slot = ephemeral_pool.acquire(32, 64, CV_8UC3);
        slot.setTo(cv::Scalar(9, 8, 7));
        orphan = ScreenshotFrame::from_published(ephemeral_pool.publish(std::move(slot)), 99, 2000);
    }
    require_true(orphan.native().at<cv::Vec3b>(0, 0) == cv::Vec3b(9, 8, 7), "frame must remain valid after pool dies");
}

void test_nemu_pixel_convert_simd_equivalence()
{
    const std::vector<std::pair<int, int>> sizes = {
            {1, 1},
            {7, 5},
            {8, 3},
            {11, 4},
            {16, 2},
            {17, 13},
            {33, 9},
            {1280, 720},
            {1920, 1080}
    };

    for (const auto& [w, h] : sizes) {
        const std::size_t byte_count = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4ULL;
        std::vector<std::uint8_t> rgba(byte_count);
        for (std::size_t i = 0; i < byte_count; ++i) {
            rgba[i] = static_cast<std::uint8_t>((i * 37ULL + 13ULL) & 0xFFULL);
        }

        // Reference via legacy OpenCV cvtColor(BGRA2RGB) + flip(0).
        cv::Mat raw(h, w, CV_8UC4, rgba.data());
        cv::Mat ref_bgr;
        cv::cvtColor(raw, ref_bgr, cv::COLOR_BGRA2RGB);
        cv::flip(ref_bgr, ref_bgr, 0);

        cv::Mat scalar_bgr;
        baas::rgba_bottom_up_to_bgr_top_down_scalar(rgba.data(), w, h, scalar_bgr);
        require_true(
                scalar_bgr.rows == h && scalar_bgr.cols == w && scalar_bgr.type() == CV_8UC3 &&
                std::memcmp(scalar_bgr.data, ref_bgr.data, static_cast<std::size_t>(w) * h * 3ULL) == 0,
                "scalar fused RGBA->BGR+flip mismatch vs OpenCV reference at " +
                        std::to_string(w) + "x" + std::to_string(h)
        );

        cv::Mat simd128_bgr;
        baas::rgba_bottom_up_to_bgr_top_down_simd128(rgba.data(), w, h, simd128_bgr);
        require_true(
                std::memcmp(simd128_bgr.data, ref_bgr.data, static_cast<std::size_t>(w) * h * 3ULL) == 0,
                "simd128 fused RGBA->BGR+flip mismatch at " + std::to_string(w) + "x" + std::to_string(h)
        );

#ifdef BAAS_NEMU_HAS_AVX2
        if (cv::checkHardwareSupport(CV_CPU_AVX2)) {
            cv::Mat avx2_bgr;
            baas::rgba_bottom_up_to_bgr_top_down_avx2(rgba.data(), w, h, avx2_bgr);
            require_true(
                    std::memcmp(avx2_bgr.data, ref_bgr.data, static_cast<std::size_t>(w) * h * 3ULL) == 0,
                    "avx2 fused RGBA->BGR+flip mismatch at " + std::to_string(w) + "x" + std::to_string(h)
            );
        }
#endif

        cv::Mat dispatched_bgr;
        baas::rgba_bottom_up_to_bgr_top_down(rgba.data(), w, h, dispatched_bgr);
        require_true(
                std::memcmp(dispatched_bgr.data, ref_bgr.data, static_cast<std::size_t>(w) * h * 3ULL) == 0,
                "dispatched fused RGBA->BGR+flip mismatch at " + std::to_string(w) + "x" + std::to_string(h)
        );
    }
}

struct LoopbackListener {
    baas::BAASSocket_t fd = INVALID_SOCKET;
    std::uint16_t port = 0;

    LoopbackListener()
    {
        require_true(baas::BAASSystemUtil::initWinsock(), "initWinsock failed");
        fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        require_true(fd != INVALID_SOCKET, "failed to create loopback listener socket");

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        require_true(
                bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != SOCKET_ERROR,
                "failed to bind loopback listener socket"
        );
        require_true(listen(fd, 8) != SOCKET_ERROR, "failed to listen on loopback socket");

        sockaddr_in bound{};
#ifdef _WIN32
        int bound_len = sizeof(bound);
#else
        socklen_t bound_len = sizeof(bound);
#endif
        require_true(
                getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &bound_len) != SOCKET_ERROR,
                "getsockname failed"
        );
        port = ntohs(bound.sin_port);
        require_true(port != 0, "ephemeral loopback port must be non-zero");
    }

    ~LoopbackListener()
    {
        if (fd != INVALID_SOCKET) {
            baas::close_socket(fd);
        }
    }

    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    [[nodiscard]] baas::BAASSocket_t accept_one() const
    {
        return accept(fd, nullptr, nullptr);
    }
};

class ThrowingScreenshot final : public BaseScreenshot {
public:
    ThrowingScreenshot()
        : BaseScreenshot(nullptr)
    {
    }

    void init() override {}

    ScreenshotFrame capture(
            FramePool&,
            const std::shared_ptr<FramePool>&,
            std::uint64_t
    ) override
    {
        throw std::runtime_error("simulated capture backend failure");
    }

    void screenshot(cv::Mat&) override
    {
        throw std::runtime_error("simulated capture backend failure");
    }

    void exit() override {}

    bool is_lossy() override
    {
        return false;
    }
};

void test_paced_frame_stream_rapid_start_stop_no_lost_wakeup()
{
    BackendCounters counters;
    BAASScreenshot ss(std::make_unique<FakeScreenshot>(counters, 32, 32), 0.0);

    baas::PacedFrameStreamConfig cfg;
    cfg.target_fps = 120.0;
    cfg.queue_capacity = 4;
    cfg.spin_tail_us = 0;

    baas::BAASPacedFrameStream stream(ss, cfg);

    // Rapid start/stop cycles while a consumer waits with a long timeout (5s) must never stall.
    for (int round = 0; round < 25; ++round) {
        stream.start();

        std::atomic<bool> consumer_entered{false};
        std::thread consumer([&]() {
            consumer_entered.store(true, std::memory_order_release);
            baas::PacedFrame pf;
            while (stream.pop_frame(pf, std::chrono::milliseconds(5000))) {
                // Drain until stream stops.
            }
        });

        while (!consumer_entered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        if (round % 3 == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const auto stop_begin = std::chrono::steady_clock::now();
        stream.stop();
        consumer.join();
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - stop_begin
        ).count();
        require_true(
                elapsed_ms < 1500,
                "BAASPacedFrameStream rapid start/stop suffered lost wakeup (elapsed_ms=" +
                        std::to_string(elapsed_ms) + ")"
        );
        require_true(!stream.is_running(), "stream must report !is_running() after stop()");
    }

    // Worker exiting via backend exception must also wake blocked pop_frame() immediately.
    BAASScreenshot failing_ss(std::make_unique<ThrowingScreenshot>(), 0.0);
    baas::BAASPacedFrameStream failing_stream(failing_ss, cfg);
    failing_stream.start();
    const auto fail_begin = std::chrono::steady_clock::now();
    baas::PacedFrame out_frame;
    const bool got = failing_stream.pop_frame(out_frame, std::chrono::milliseconds(5000));
    const auto fail_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - fail_begin
    ).count();
    failing_stream.stop();
    require_true(!got, "failing stream must not emit a frame");
    require_true(fail_elapsed_ms < 1500, "pop_frame must wake immediately on worker exception");
    require_true(
            !failing_stream.stats().last_error.empty(),
            "failing stream stats must record worker error message"
    );
}

#ifdef BAAS_DEVICE_ENABLE_SCRCPY
void test_scrcpy_client_abrupt_eof_no_deadlock()
{
    LoopbackListener listener;

    baas::BAASSocket_t client_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    require_true(client_sock != INVALID_SOCKET, "failed to create scrcpy test client socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(listener.port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    require_true(
            connect(client_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != SOCKET_ERROR,
            "failed to connect scrcpy test client socket"
    );
    baas::BAASSocket_t server_sock = listener.accept_one();
    require_true(server_sock != INVALID_SOCKET, "failed to accept scrcpy test server socket");

    auto client = baas::BAASScrcpyClient::create_for_socket(client_sock, INVALID_SOCKET, "test_eof");
    require_true(client->start_from_connected_socket(), "start_from_connected_socket must succeed");

    std::promise<bool> woke_with_error;
    auto woke_future = woke_with_error.get_future();
    std::thread waiter([&]() {
        try {
            (void)client->capture_frame(nullptr, 1);
            woke_with_error.set_value(false);
        } catch (const baas::RuntimeError&) {
            woke_with_error.set_value(true);
        } catch (...) {
            woke_with_error.set_value(false);
        }
    });

    // Give waiter time to park in frame_cv_.wait, then abruptly close server side (EOF).
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    baas::close_socket(server_sock);

    const auto status = woke_future.wait_for(std::chrono::milliseconds(2000));
    require_true(
            status == std::future_status::ready,
            "BAASScrcpyClient::capture_frame deadlocked after abrupt video socket EOF"
    );
    require_true(woke_future.get(), "capture_frame must throw RuntimeError on video socket EOF");
    waiter.join();
    require_true(!client->get_alive(), "BAASScrcpyClient must mark alive=false on EOF");
    client->stop();
}
#endif

void test_adb_screenshot_png_preservation_and_configurable_port()
{
    // Build a deterministic 16x12 BGR test image and encode it to PNG.
    cv::Mat expected(12, 16, CV_8UC3);
    for (int y = 0; y < expected.rows; ++y) {
        for (int x = 0; x < expected.cols; ++x) {
            expected.at<cv::Vec3b>(y, x) = cv::Vec3b(
                    static_cast<unsigned char>((x * 13 + y * 5) & 0xFF),
                    static_cast<unsigned char>((x * 7 + y * 17) & 0xFF),
                    static_cast<unsigned char>((x * 3 + y * 29) & 0xFF)
            );
        }
    }
    std::vector<unsigned char> encoded_png;
    require_true(cv::imencode(".png", expected, encoded_png), "imencode png failed");
    const std::string base_png(reinterpret_cast<const char*>(encoded_png.data()), encoded_png.size());

    // 1. Direct decode_png_bytes checks: trailing 0x0A, 0x0D, 0x0D 0x0A, and legacy PTY CRLF header.
    const std::vector<std::string> variants = {
            base_png,
            base_png + "\n",
            base_png + "\r",
            base_png + "\r\n"
    };
    for (const auto& payload : variants) {
        cv::Mat decoded;
        require_true(
                baas::AdbScreenshot::decode_png_bytes(payload, decoded),
                "AdbScreenshot::decode_png_bytes must decode valid PNG preserving trailing 0x0A/0x0D"
        );
        require_true(
                decoded.rows == expected.rows && decoded.cols == expected.cols &&
                decoded.type() == expected.type() &&
                std::memcmp(decoded.data, expected.data, expected.total() * expected.elemSize()) == 0,
                "Decoded PNG pixels must match original losslessly"
        );
    }

    std::string crlf_mangled;
    crlf_mangled.reserve(base_png.size() + 32);
    for (char ch : base_png) {
        if (ch == '\n') {
            crlf_mangled.push_back('\r');
        }
        crlf_mangled.push_back(ch);
    }
    {
        cv::Mat decoded_crlf;
        require_true(
                baas::AdbScreenshot::decode_png_bytes(crlf_mangled, decoded_crlf),
                "AdbScreenshot::decode_png_bytes must normalize legacy PTY CRLF-mangled PNG"
        );
        require_true(
                std::memcmp(decoded_crlf.data, expected.data, expected.total() * expected.elemSize()) == 0,
                "Legacy PTY CRLF-normalized PNG must match original losslessly"
        );
    }

    // 2. Spin up a loopback mock ADB server on an ephemeral (non-5037) port to verify:
    //    (a) configurable ADB host/port in list_device, iter_device, shellBytes, prepareSync/stat;
    //    (b) binary shell stream preserves trailing 0x0D / 0x0A bytes verbatim.
    LoopbackListener adb_server;
    const std::string png_with_crlf_tail = base_png + "\r\n";
    const std::string raw_binary_tail = std::string("BIN\x00\x01\r\n\n\r", 9);

    auto read_adb_packet = [](baas::BAASSocket_t s, std::string& out) -> bool {
        char len_buf[4];
        int got = 0;
        while (got < 4) {
            const int n = recv(s, len_buf + got, 4 - got, 0);
            if (n <= 0) {
                return false;
            }
            got += n;
        }
        const int payload_len = baas::BAASStringUtil::hex2int(std::string(len_buf, 4), 4);
        out.assign(static_cast<std::size_t>(payload_len), '\0');
        int r = 0;
        while (r < payload_len) {
            const int n = recv(s, out.data() + r, payload_len - r, 0);
            if (n <= 0) {
                return false;
            }
            r += n;
        }
        return true;
    };

    std::atomic<bool> stop_server{false};
    std::thread mock_server([&]() {
        // Expect 4 connections: list_device, iter_device, shell screencap, shell binary tail, stat (5 total).
        for (int req = 0; req < 5 && !stop_server.load(); ++req) {
            baas::BAASSocket_t client = adb_server.accept_one();
            if (client == INVALID_SOCKET) {
                break;
            }
            std::string cmd;
            if (!read_adb_packet(client, cmd)) {
                baas::close_socket(client);
                continue;
            }
            if (cmd == "host:devices") {
                const std::string body = "emulator-5554\tdevice\n";
                const std::string reply =
                        "OKAY" + baas::BAASStringUtil::int2hex(static_cast<int>(body.size())) + body;
                send(client, reply.data(), static_cast<int>(reply.size()), 0);
            } else if (cmd == "host:transport:emulator-5554") {
                send(client, "OKAY", 4, 0);
                std::string subcmd;
                if (read_adb_packet(client, subcmd)) {
                    if (subcmd == "shell:screencap -p") {
                        send(client, "OKAY", 4, 0);
                        send(client, png_with_crlf_tail.data(), static_cast<int>(png_with_crlf_tail.size()), 0);
                    } else if (subcmd == "shell:raw_tail") {
                        send(client, "OKAY", 4, 0);
                        send(client, raw_binary_tail.data(), static_cast<int>(raw_binary_tail.size()), 0);
                    } else if (subcmd == "sync:") {
                        send(client, "OKAY", 4, 0);
                        // Read STAT + 4B path len + path.
                        char hdr[8];
                        int got = 0;
                        while (got < 8) {
                            const int n = recv(client, hdr + got, 8 - got, 0);
                            if (n <= 0) {
                                break;
                            }
                            got += n;
                        }
                        if (got == 8) {
                            const int path_len =
                                    static_cast<unsigned char>(hdr[4]) |
                                    (static_cast<unsigned char>(hdr[5]) << 8) |
                                    (static_cast<unsigned char>(hdr[6]) << 16) |
                                    (static_cast<unsigned char>(hdr[7]) << 24);
                            std::string path(static_cast<std::size_t>(path_len), '\0');
                            int pr = 0;
                            while (pr < path_len) {
                                const int n = recv(client, path.data() + pr, path_len - pr, 0);
                                if (n <= 0) {
                                    break;
                                }
                                pr += n;
                            }
                            // Respond STAT + mode(4B) + size=12345(4B LE) + mtime(4B).
                            std::string stat_resp = "STAT";
                            stat_resp += baas::BAASStringUtil::changeEndian(0100644);
                            stat_resp += baas::BAASStringUtil::changeEndian(12345);
                            stat_resp += baas::BAASStringUtil::changeEndian(1700000000);
                            send(client, stat_resp.data(), static_cast<int>(stat_resp.size()), 0);
                        }
                    }
                }
            }
            baas::close_socket(client);
        }
    });

    const std::string port_str = std::to_string(adb_server.port);
    baas::BAASAdbClient custom_client("127.0.0.1", port_str, 2000.0);

    std::vector<std::pair<std::string, int>> listed;
    baas::BAASAdbClient::list_device(listed, "127.0.0.1", port_str, 2000.0);
    require_true(
            listed.size() == 1 && listed[0].first == "emulator-5554" && listed[0].second == 1,
            "BAASAdbClient::list_device must support configurable non-5037 port"
    );

    auto iterated = custom_client.iter_device();
    require_true(
            iterated.size() == 1 && iterated[0]->getSerial() == "emulator-5554",
            "BAASAdbClient::iter_device must query configured non-5037 port"
    );

    std::string captured_png;
    require_true(iterated[0]->shellBytes("screencap -p", captured_png, 2000.0), "shellBytes screencap failed");
    require_true(
            captured_png == png_with_crlf_tail,
            "ADB raw shellBytes must preserve trailing 0x0D/0x0A bytes verbatim"
    );
    cv::Mat decoded_wire;
    require_true(
            baas::AdbScreenshot::decode_png_bytes(captured_png, decoded_wire),
            "decode_png_bytes must decode wire PNG with trailing 0x0D/0x0A"
    );
    require_true(
            std::memcmp(decoded_wire.data, expected.data, expected.total() * expected.elemSize()) == 0,
            "Wire PNG pixels must match expected"
    );

    std::string captured_tail;
    require_true(iterated[0]->shellBytes("raw_tail", captured_tail, 2000.0), "shellBytes raw_tail failed");
    require_true(
            captured_tail == raw_binary_tail,
            "Binary shell payload ending in 0x0D/0x0A must not be truncated"
    );

    const int remote_sz = iterated[0]->stat("/data/local/tmp/probe");
    require_true(
            remote_sz == 12345,
            "BAASAdbBaseDevice::prepareSync/stat must use client configured non-5037 port"
    );

    stop_server.store(true);
    mock_server.join();
}

void test_connection_attr_unicode_path_roundtrip()
{
    ScopedTempDir base("unicode_attr");
    const std::filesystem::path unicode_dir =
            base.dir / baas::BAASTextUtil::utf8_to_path("测试_テスト_café");
    std::filesystem::create_directories(unicode_dir);

    const std::string expected_emu_path = "D:/模拟器/MuMu_テスト/Player-12.0";
    const std::filesystem::path cfg_file = unicode_dir / "config.json";
    {
        std::ofstream ofs(cfg_file, std::ios::binary);
        ofs << "{\n"
            << "    \"emulator\": {\n"
            << "        \"serial\": \"16384\",\n"
            << "        \"package_name\": \"auto\",\n"
            << "        \"server\": \"auto\",\n"
            << "        \"language\": \"auto\",\n"
            << "        \"emulator_folder_path\": \"" << expected_emu_path << "\"\n"
            << "    }\n"
            << "}\n";
    }

    const BAASUserConfig user_cfg(cfg_file);
    const DeviceConnectConfig connect_cfg = DeviceConnectConfig::from_user_config(user_cfg);
    require_true(
            connect_cfg.emulator_folder_path == expected_emu_path,
            "DeviceConnectConfig::from_user_config must preserve UTF-8 Unicode emulator_folder_path"
    );

    const std::string cfg_utf8 = baas::BAASTextUtil::path_to_utf8(cfg_file);
    BAASConnectionAttr attr_from_utf8_path(cfg_utf8);
    require_true(
            attr_from_utf8_path.get_serial() == "127.0.0.1:16384",
            "BAASConnectionAttr(utf8_cfg_path) must load Unicode config path and revise serial"
    );
    require_true(
            attr_from_utf8_path.connect_config().emulator_folder_path == expected_emu_path,
            "BAASConnectionAttr(utf8_cfg_path) must round-trip UTF-8 emulator_folder_path without ACP corruption"
    );

    // Verify adb_binary() also round-trips a Unicode path cleanly in UTF-8.
    const std::filesystem::path unicode_adb = unicode_dir / "adb.exe";
    {
        std::ofstream ofs(unicode_adb, std::ios::binary);
        ofs << "stub";
    }
    const auto prev_paths = baas::runtime_paths();
    auto custom_paths = prev_paths;
    custom_paths.adb_path = unicode_adb;
    baas::apply_runtime_paths(custom_paths);
    const std::string resolved_adb = BAASConnectionAttr::adb_binary();
    baas::apply_runtime_paths(prev_paths);
    require_true(
            resolved_adb == baas::BAASTextUtil::path_to_utf8(unicode_adb),
            "BAASConnectionAttr::adb_binary must return exact UTF-8 for Unicode runtime adb_path"
    );
}

class OverlapDetectControl final : public BaseControl {
public:
    OverlapDetectControl()
        : BaseControl(nullptr)
    {
    }

    void init() override {}

    void click(
            int,
            int
    ) override
    {
        enter_and_sleep();
    }

    void long_click(
            int,
            int,
            double
    ) override
    {
        enter_and_sleep();
    }

    void swipe(
            int,
            int,
            int,
            int,
            double
    ) override
    {
        enter_and_sleep();
    }

    void exit() override {}

    std::atomic<int> in_flight{0};
    std::atomic<int> max_in_flight{0};
    std::atomic<int> completed{0};

private:
    void enter_and_sleep()
    {
        const int cur = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
        int prev_max = max_in_flight.load(std::memory_order_acquire);
        while (cur > prev_max && !max_in_flight.compare_exchange_weak(prev_max, cur)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        in_flight.fetch_sub(1, std::memory_order_acq_rel);
        completed.fetch_add(1, std::memory_order_relaxed);
    }
};

void test_control_concurrency_and_nemu_bounds()
{
    // 1. Null connection must throw ValueError (runtime check, not Release-stripped assert).
    bool ctrl_null_threw = false;
    try {
        BAASControl bad_ctrl("adb", 1.0, nullptr);
        (void)bad_ctrl;
    } catch (const baas::ValueError&) {
        ctrl_null_threw = true;
    }
    require_true(ctrl_null_threw, "BAASControl(null connection) must throw ValueError");

    bool shot_null_threw = false;
    try {
        BAASScreenshot bad_shot("adb", nullptr, 0.0);
        (void)bad_shot;
    } catch (const baas::ValueError&) {
        shot_null_threw = true;
    }
    require_true(shot_null_threw, "BAASScreenshot(null connection) must throw ValueError");

    // 2. Concurrent click/long_click/swipe through BAASControl must never interleave.
    auto backend = std::make_unique<OverlapDetectControl>();
    OverlapDetectControl* raw = backend.get();
    BAASControl ctrl(std::move(backend), 1.0);

    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 8; ++i) {
                if ((t + i) % 3 == 0) {
                    ctrl.click(100, 100, static_cast<std::uint8_t>(OFFSET_TYPE_NOCHANGE), 0, "mt_click");
                } else if ((t + i) % 3 == 1) {
                    ctrl.long_click(100, 100, 0.01, static_cast<std::uint8_t>(OFFSET_TYPE_NOCHANGE), 0);
                } else {
                    ctrl.swipe(10, 10, 200, 200, 0.01);
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    require_true(raw->completed.load() == 48, "All 48 concurrent control actions must complete");
    require_true(
            raw->max_in_flight.load() == 1,
            "BAASControl mutex must serialize concurrent click/long_click/swipe without interleaving"
    );

#ifdef _WIN32
    // 3. BAASNemu touch target & finger/contact id bounds validation.
    require_true(
            baas::BAASNemu::validate_touch_target(1, 0, 0, 0, {1280, 720}, 0),
            "Valid Nemu touch target at origin must pass"
    );
    require_true(
            baas::BAASNemu::validate_touch_target(1, 0, 1279, 719, {1280, 720}, baas::BAASNemu::kMaxTouchContacts - 1),
            "Valid Nemu touch target at max in-bounds coordinate and finger id must pass"
    );
    require_true(
            !baas::BAASNemu::validate_touch_target(0, 0, 100, 100, {1280, 720}, 0),
            "Invalid Nemu connection_id <= 0 must be rejected"
    );
    require_true(
            !baas::BAASNemu::validate_touch_target(1, -1, 100, 100, {1280, 720}, 0),
            "Invalid Nemu display_id < 0 must be rejected"
    );
    require_true(
            !baas::BAASNemu::validate_touch_target(1, 0, 100, 100, {1280, 720}, -1),
            "Negative Nemu finger/contact id must be rejected"
    );
    require_true(
            !baas::BAASNemu::validate_touch_target(1, 0, 100, 100, {1280, 720}, baas::BAASNemu::kMaxTouchContacts),
            "Out-of-bounds Nemu finger/contact id must be rejected"
    );
    require_true(
            !baas::BAASNemu::validate_touch_target(1, 0, -1, 100, {1280, 720}, 0),
            "Negative x coordinate must be rejected"
    );
    require_true(
            !baas::BAASNemu::validate_touch_target(1, 0, 1280, 100, {1280, 720}, 0),
            "x >= width must be rejected"
    );
    require_true(
            !baas::BAASNemu::validate_touch_target(1, 0, 100, 720, {1280, 720}, 0),
            "y >= height must be rejected"
    );

    // 4. BAASLdopengl Unicode path missing DLL must throw LDOpenGLError cleanly (no ACP crash).
    ScopedTempDir ld_temp("ld_unicode");
    const std::filesystem::path ld_dir = ld_temp.dir / baas::BAASTextUtil::utf8_to_path("雷电模拟器_テスト");
    std::filesystem::create_directories(ld_dir);
    bool ld_threw = false;
    try {
        baas::BAASLdopengl ld(baas::BAASTextUtil::path_to_utf8(ld_dir));
        (void)ld;
    } catch (const baas::LDOpenGLError&) {
        ld_threw = true;
    }
    require_true(ld_threw, "BAASLdopengl with Unicode path missing DLL must throw LDOpenGLError");
#endif
}

} // namespace

int main()
{
    baas::init_path();

    test_revise_serial_and_pair_helpers();
    test_zero_disk_write_device_connect_config();
    test_polymorphic_raii_screenshot_and_control();
    test_frame_pool_and_screenshot_frame_plan_b();
    test_nemu_pixel_convert_simd_equivalence();
    test_paced_frame_stream_rapid_start_stop_no_lost_wakeup();
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
    test_scrcpy_client_abrupt_eof_no_deadlock();
#endif
    test_adb_screenshot_png_preservation_and_configurable_port();
    test_connection_attr_unicode_path_roundtrip();
    test_control_concurrency_and_nemu_bounds();

    std::cout << "DeviceLayerTest PASSED all checks." << std::endl;
    return 0;
}
