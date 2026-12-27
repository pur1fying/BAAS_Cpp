#ifndef BAAS_CPP_BAAS_H_
#define BAAS_CPP_BAAS_H_

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include "ScreenshotFrame.h"
#include "device/control/BAASControl.h"
#include "device/screenshot/BAASScreenshot.h"
#include "feature/FeatureCache.h"
#include "feature/FeatureContext.h"
#include "ocr_server/IOcrBackend.h"
#include "procedure/ProcedureContext.h"

BAAS_NAMESPACE_BEGIN

class BAAS {
public:
    static void check_config(const std::string& config_name);

    explicit BAAS(const std::string& config_name);

    BAAS(
            const std::filesystem::path& config_file_path,
            const std::string& instance_name
    );

    ~BAAS();

    BAAS(const BAAS&) = delete;
    BAAS& operator=(const BAAS&) = delete;

    void set_ocr_backend(std::shared_ptr<IOcrBackend> backend);

    [[nodiscard]] std::shared_ptr<IOcrBackend> ocr_backend_shared();

    IOcrBackend& ocr_backend();

    void update_screenshot_array();

    void i_update_screenshot_array();

    [[nodiscard]] ScreenshotFrame latest_frame() const;

    [[nodiscard]] inline bool is_running() const noexcept
    {
        return flag_run.load(std::memory_order_acquire);
    }

    inline void stop() noexcept
    {
        flag_run.store(false, std::memory_order_release);
    }

    [[nodiscard]] inline BAASUserConfig* get_config() const noexcept
    {
        return config.get();
    }

    [[nodiscard]] inline const std::string& get_server() const noexcept
    {
        return server;
    }

    [[nodiscard]] inline const std::string& get_language() const noexcept
    {
        return language;
    }

    [[nodiscard]] inline const std::string& get_image_resource_prefix() const noexcept
    {
        return image_resource_prefix;
    }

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

    [[nodiscard]] FeatureContext make_feature_context(bool show_log = false) const;

    bool feature_appear(
            const std::string& feature_name,
            FeatureMatchResult& output,
            bool show_log = false
    );

    void reset_all_feature();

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
    void _init_from_loaded_config();

    void ensure_running() const;

    std::mutex ocr_backend_mutex_;
    std::shared_ptr<IOcrBackend> ocr_backend_;

    std::string image_resource_prefix;
    std::string rgb_feature_key;
    std::string server;
    std::string language;
    bool script_show_image_compare_log = false;
    std::atomic<bool> flag_run{false};
    ScreenshotFrame latest_frame_;
    double screen_ratio = 1.0;

    std::unique_ptr<BAASUserConfig> config;
    std::unique_ptr<BAASConnection> connection;
    std::unique_ptr<BAASScreenshot> screenshot;
    std::unique_ptr<BAASControl> control;
    FeatureCache feature_cache_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAAS_H_
