#ifndef BAAS_CPP_BAAS_H_
#define BAAS_CPP_BAAS_H_

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "ScreenshotFrame.h"
#include "device/control/BAASControl.h"
#include "device/screenshot/BAASScreenshot.h"
#include "feature/FeatureCache.h"
#include "feature/FeatureContext.h"
#include "ocr/OcrStruct.h"
#include "ocr_server/IOcrBackend.h"
#include "procedure/ProcedureContext.h"

BAAS_NAMESPACE_BEGIN

class BAAS {
public:
    static void check_config(const std::string& config_name);

    static void check_user_config(const std::string& config_name);

    static void write_all_default_config(const std::filesystem::path& dir);

    explicit BAAS(const std::string& config_name);

    BAAS(
            const std::filesystem::path& config_file_path,
            const std::string& instance_name
    );

    ~BAAS();

    void set_ocr_backend(std::unique_ptr<IOcrBackend> backend);
    IOcrBackend& ocr_backend();

    BAAS(const BAAS&) = delete;
    BAAS& operator=(const BAAS&) = delete;

    void update_screenshot_array();

    void i_update_screenshot_array();

    [[nodiscard]] ScreenshotFrame latest_frame() const;

    void set_latest_frame(const ScreenshotFrame& frame);

    [[nodiscard]] cv::Mat crop_native_copy(const BAASRectangle& region_1280) const;

    void get_latest_screenshot_clone(cv::Mat& img);

    void get_latest_screenshot(cv::Mat& img);

    void set_latest_screenshot(cv::Mat& img);

    void get_latest_screenshot(
            cv::Mat& img,
            const BAASRectangle& region
    );

    void get_each_round_type(std::vector<int>& round_type);

    std::optional<int> point2type(const BAASPoint& point);

    bool judge_rgb_range(
            const BAASPoint& point,
            const cv::Vec3b& min,
            const cv::Vec3b& max
    );

    [[nodiscard]] bool has_screenshot() const;

    [[nodiscard]] inline bool is_running() const noexcept
    {
        return flag_run.load(std::memory_order_acquire);
    }

    inline void stop() noexcept
    {
        flag_run.store(false, std::memory_order_release);
    }

    [[nodiscard]] inline BAASConnection* get_connection() const noexcept
    {
        return connection.get();
    }

    [[nodiscard]] inline BAASUserConfig* get_config() const noexcept
    {
        return config.get();
    }

    [[nodiscard]] inline BAASLogger* get_logger() const noexcept
    {
        return logger;
    }

    [[nodiscard]] inline BAASScreenshot* get_screenshot() const noexcept
    {
        return screenshot.get();
    }

    [[nodiscard]] inline BAASControl* get_control() const noexcept
    {
        return control.get();
    }

    [[nodiscard]] inline double get_screen_ratio() const noexcept
    {
        return screen_ratio;
    }

    void click(
            BAASPoint point,
            const std::string& description = ""
    );

    void click(
            BAASPoint point,
            int count = 1,
            std::uint8_t type = 1,
            int offset = 5,
            double click_interval = 0.0,
            double pre_wait = 0.0,
            double post_wait = 0.0,
            const std::string& description = ""
    );

    void click(
            int x,
            int y,
            int count = 1,
            std::uint8_t type = 1,
            int offset = 5,
            double click_interval = 0.0,
            double pre_wait = 0.0,
            double post_wait = 0.0,
            const std::string& description = ""
    );

    void long_click(
            BAASPoint point,
            double duration,
            std::uint8_t type = 1,
            int offset = 5
    );

    void long_click(
            int x,
            int y,
            double duration,
            std::uint8_t type = 1,
            int offset = 5
    );

    void swipe(
            BAASPoint start,
            BAASPoint end,
            double duration
    );

    void swipe(
            int x1,
            int y1,
            int x2,
            int y2,
            double duration
    );

    void wait_region_static(
            const BAASRectangle& region,
            double frame_diff_ratio = 0.8,
            double min_static_time = 2.0,
            int min_frame_cnt = 5,
            double max_execute_time = 60.0
    );

    void screenshot_cut(
            const BAASRectangle& region,
            cv::Mat& output
    );

    void ocr_for_single_line(
            const std::string& language_code,
            TextLine& result,
            const BAASRectangle& region = {0, 0, 1280, 720},
            const std::string& log_content = std::string(),
            const std::string& candidates = std::string()
    );

    void ocr(
            const std::string& language_code,
            OcrResult& result,
            const BAASRectangle& region = {0, 0, 1280, 720},
            const std::string& candidates = std::string()
    );

    [[nodiscard]] FeatureContext make_feature_context(bool show_log = false) const;

    bool feature_appear(
            const std::string& feature_name,
            FeatureMatchResult& output,
            bool show_log = false
    );

    bool feature_appear(const std::string& feature_name);

    void reset_feature(const std::string& name);

    void reset_all_feature();

    [[nodiscard]] inline const std::string& get_image_resource_prefix() const noexcept
    {
        return image_resource_prefix;
    }

    [[nodiscard]] inline const std::string& get_rgb_feature_key() const noexcept
    {
        return rgb_feature_key;
    }

    void solve_procedure(
            const std::string& procedure_name,
            bool skip_first_screenshot = false
    );

    void solve_procedure(
            const std::string& procedure_name,
            const ProcedurePatch& patch,
            bool skip_first_screenshot = false
    );

    void solve_procedure(
            const std::string& procedure_name,
            ProcedureResult& result,
            bool skip_first_screenshot = false
    );

    void solve_procedure(
            const std::string& procedure_name,
            ProcedureResult& result,
            const ProcedurePatch& patch,
            bool skip_first_screenshot = false
    );

private:
    std::unique_ptr<IOcrBackend> ocr_backend_;
    void _init_from_loaded_config();

    void ensure_running() const;

    std::string image_resource_prefix;
    std::string rgb_feature_key;
    std::string server;
    std::string language;
    bool script_show_image_compare_log = false;
    std::atomic<bool> flag_run{false};
    ScreenshotFrame latest_frame_;
    double screen_ratio = 1.0;

    BAASLogger* logger = nullptr;
    std::unique_ptr<BAASUserConfig> config;
    std::unique_ptr<BAASConnection> connection;
    std::unique_ptr<BAASScreenshot> screenshot;
    std::unique_ptr<BAASControl> control;
    FeatureCache feature_cache_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAAS_H_
