#include "ScreenshotFrame.h"
#include "device/BAASAdbUtils.h"
#include "device/BAASConnection.h"
#include "device/BAASConnectionAttr.h"
#include "device/NemuPixelConvert.h"
#include "device/control/BAASControl.h"
#include "device/control/BaseControl.h"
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
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASLogger.h"

using baas::BAASConnection;
using baas::BAASConnectionAttr;
using baas::BAASControl;
using baas::BAASLogger;
using baas::BAASPoint;
using baas::BAASRectangle;
using baas::BAASScreenshot;
using baas::BAASUserConfig;
using baas::BaseControl;
using baas::BaseScreenshot;
using baas::DeviceConnectConfig;
using baas::FramePool;
using baas::LoggerMode;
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
                baas::BAASGlobalLogger,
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
                baas::BAASGlobalLogger,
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
        BAASControl ctrl_wrapper(std::move(fake_ctrl), 1.5, baas::BAASGlobalLogger);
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
            baas::BAASGlobalLogger,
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

} // namespace

int main()
{
    BAASLogger::set_global_mode(LoggerMode::NULL_SINK);
    baas::BAASGlobalLogger = baas::GlobalLogger::getGlobalLogger();
    baas::init_path();

    test_revise_serial_and_pair_helpers();
    test_zero_disk_write_device_connect_config();
    test_polymorphic_raii_screenshot_and_control();
    test_frame_pool_and_screenshot_frame_plan_b();
    test_nemu_pixel_convert_simd_equivalence();

    std::cout << "DeviceLayerTest PASSED all checks." << std::endl;
    return 0;
}
