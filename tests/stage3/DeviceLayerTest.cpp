#include "device/BAASAdbUtils.h"
#include "device/BAASConnection.h"
#include "device/BAASConnectionAttr.h"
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
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASLogger.h"

using baas::BAASConnection;
using baas::BAASConnectionAttr;
using baas::BAASControl;
using baas::BAASLogger;
using baas::BAASPoint;
using baas::BAASScreenshot;
using baas::BAASUserConfig;
using baas::BaseControl;
using baas::BaseScreenshot;
using baas::DeviceConnectConfig;
using baas::LoggerMode;
using baas::RequestHumanTakeOver;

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
            baas::MuMu_serial2instance_id("127.0.0.1:16416") == 1,
            "MuMu12 instance id calculation mismatch"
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

} // namespace

int main()
{
    BAASLogger::set_global_mode(LoggerMode::NULL_SINK);
    baas::BAASGlobalLogger = baas::GlobalLogger::getGlobalLogger();
    baas::init_path();

    test_revise_serial_and_pair_helpers();
    test_zero_disk_write_device_connect_config();
    test_polymorphic_raii_screenshot_and_control();

    std::cout << "DeviceLayerTest PASSED all checks." << std::endl;
    return 0;
}
