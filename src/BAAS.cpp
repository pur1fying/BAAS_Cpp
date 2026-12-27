#include "BAAS.h"

#include <fstream>
#include <mutex>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"
#include "ocr_server/LocalOcrBackend.h"
#include "procedure/BAASProcedure.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("runtime.baas");

void write_all_default_config(const std::filesystem::path& dir)
{
    BAAS_LOG_INFO(kLog, "baas.config_write_default_all", "dir", dir);
    std::ofstream ofs(dir / "config.json");
    ofs << config_template->get_config().dump(4);
}

void check_user_config(const std::string& config_name)
{
    const std::filesystem::path user_config_path = BAAS_CONFIG_DIR / config_name / "config.json";
    bool write_default = false;
    if (!std::filesystem::exists(user_config_path)) {
        BAAS_LOG_INFO(kLog, "baas.user_config_missing", "path", user_config_path);
        write_default = true;
    } else {
        std::ifstream file(user_config_path);
        if (!nlohmann::json::accept(file)) {
            BAAS_LOG_WARN(kLog, "baas.user_config_invalid", "path", user_config_path);
            write_default = true;
        }
    }
    if (write_default) {
        BAAS_LOG_INFO(kLog, "baas.user_config_write_default", "path", user_config_path);
        std::ofstream ofs(user_config_path);
        ofs << config_template->get_config().dump(4);
    }
}

class SessionProcedureContext final : public ProcedureContext {
public:
    explicit SessionProcedureContext(BAAS& session)
        : session_(session)
    {
    }

    [[nodiscard]] bool is_running() const override
    {
        return session_.is_running();
    }

    void update_screenshot_and_reset_features() override
    {
        session_.update_screenshot_array();
        session_.reset_all_feature();
    }

    bool feature_appear(
            const std::string& feature_name,
            FeatureMatchResult& result,
            bool show_log
    ) override
    {
        return session_.feature_appear(feature_name, result, show_log);
    }

    void click(
            int x,
            int y,
            int count,
            std::uint8_t type,
            int offset,
            double click_interval,
            double pre_wait,
            double post_wait,
            const std::string& description
    ) override
    {
        session_.click(x, y, count, type, offset, click_interval, pre_wait, post_wait, description);
    }

    [[nodiscard]] bool show_compare_log() const noexcept override
    {
        return session_.get_config() != nullptr
                       ? session_.get_config()->script_show_image_compare_log()
                       : false;
    }

private:
    BAAS& session_;
};

} // namespace

BAAS::BAAS(const std::string& config_name)
{
    BAAS_LOG_INFO(kLog, "baas.instance_init", "config_name", config_name);

    const std::filesystem::path user_cfg_rel = std::filesystem::path(config_name) / "config.json";
    config = std::make_unique<BAASUserConfig>(user_cfg_rel);
    _init_from_loaded_config();
}

BAAS::BAAS(
        const std::filesystem::path& config_file_path,
        const std::string& instance_name
)
{
    BAAS_LOG_INFO(kLog, "baas.instance_init", "instance_name", instance_name, "config_path", config_file_path);

    config = std::make_unique<BAASUserConfig>(config_file_path, false);
    _init_from_loaded_config();
}

void BAAS::_init_from_loaded_config()
{
    if (config_name_change != nullptr) {
        config->update_name();
    }
    if (config_template != nullptr) {
        config->config_update();
    }

    flag_run.store(true, std::memory_order_release);

    script_show_image_compare_log = config->script_show_image_compare_log();
    BAAS_LOG_INFO(kLog, "baas.config_loaded", "show_image_compare_log", script_show_image_compare_log);

    connection = std::make_unique<BAASConnection>(*config);

    server = connection->get_server();
    language = connection->get_language();
    image_resource_prefix = server + "." + language + ".";
    rgb_feature_key = server + "_" + language;

    if (resource != nullptr) {
        resource->load(server, language);
    }

    screenshot = std::make_unique<BAASScreenshot>(
            config->screenshot_method(),
            connection.get(),
            config->screenshot_interval()
    );
    BAAS_LOG_INFO(kLog, "baas.screenshot_ready", "method", config->screenshot_method());
    screen_ratio = screenshot->get_screen_ratio();

    control = std::make_unique<BAASControl>(config->control_method(), screen_ratio, connection.get());

    if (BAASProcedure::get_procedure_list().empty() && std::filesystem::exists(BAAS_PROCEDURE_DIR)) {
        BAASProcedure::load();
    }

    FeatureContext initial_ctx;
    initial_ctx.image_resource_prefix = image_resource_prefix;
    initial_ctx.rgb_feature_key = rgb_feature_key;
    initial_ctx.screen_ratio = screen_ratio;
    initial_ctx.show_log = script_show_image_compare_log;
    feature_cache_.init(initial_ctx);
}

BAAS::~BAAS() = default;

void BAAS::set_ocr_backend(std::shared_ptr<IOcrBackend> backend)
{
    std::shared_ptr<IOcrBackend> old_backend;
    {
        std::lock_guard<std::mutex> lock(ocr_backend_mutex_);
        old_backend = std::move(ocr_backend_);
        ocr_backend_ = std::move(backend);
    }
}

std::shared_ptr<IOcrBackend> BAAS::ocr_backend_shared()
{
    std::lock_guard<std::mutex> lock(ocr_backend_mutex_);
    if (!ocr_backend_) {
        ocr_backend_ = std::make_shared<LocalOcrBackend>();
    }
    return ocr_backend_;
}

IOcrBackend& BAAS::ocr_backend()
{
    return *ocr_backend_shared();
}

void BAAS::ensure_running() const
{
    if (!is_running()) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
}

void BAAS::click(
        int x,
        int y,
        int count,
        std::uint8_t type,
        int offset,
        double click_interval,
        double pre_wait,
        double post_wait,
        const std::string& description
)
{
    ensure_running();
    control->click(x, y, count, type, offset, click_interval, pre_wait, post_wait, description);
}

FeatureContext BAAS::make_feature_context(bool show_log) const
{
    return feature_cache_.context(show_log);
}

bool BAAS::feature_appear(
        const std::string& feature_name,
        FeatureMatchResult& output,
        bool show_log
)
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    ensure_running();
    return feature_cache_.appear(feature_name, output, show_log);
}

void BAAS::reset_all_feature()
{
    feature_cache_.reset_all();
}

void BAAS::update_screenshot_array()
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    ensure_running();
    latest_frame_ = screenshot->capture();
    feature_cache_.set_frame(latest_frame_);
}

void BAAS::i_update_screenshot_array()
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    ensure_running();
    latest_frame_ = screenshot->immediate_capture();
    feature_cache_.set_frame(latest_frame_);
}

ScreenshotFrame BAAS::latest_frame() const
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    ensure_running();
    return latest_frame_;
}

void BAAS::check_config(const std::string& config_name)
{
    BAAS_LOG_INFO(kLog, "baas.config_check", "name", config_name);
    const std::filesystem::path config_dir = BAAS_CONFIG_DIR / config_name;
    if (!std::filesystem::exists(config_dir)) {
        BAAS_LOG_INFO(kLog, "baas.config_dir_create", "path", config_dir);
        std::filesystem::create_directories(config_dir);
        write_all_default_config(config_dir);
    } else {
        check_user_config(config_name);
    }
}

void BAAS::solve_procedure(
        const std::string& procedure_name,
        bool skip_first_screenshot
)
{
    ProcedureResult unused_result;
    solve_procedure(procedure_name, unused_result, skip_first_screenshot);
}

void BAAS::solve_procedure(
        const std::string& procedure_name,
        const ProcedurePatch& patch,
        bool skip_first_screenshot
)
{
    ProcedureResult unused_result;
    solve_procedure(procedure_name, unused_result, patch, skip_first_screenshot);
}

void BAAS::solve_procedure(
        const std::string& procedure_name,
        ProcedureResult& result,
        bool skip_first_screenshot
)
{
    const auto procedure = BAASProcedure::find_procedure(procedure_name);
    if (!procedure) {
        BAAS_LOG_ERROR(kLog, "baas.procedure_not_found", "name", procedure_name);
        return;
    }
    SessionProcedureContext ctx(*this);
    procedure->implement(ctx, result, nullptr, skip_first_screenshot);
}

void BAAS::solve_procedure(
        const std::string& procedure_name,
        ProcedureResult& result,
        const ProcedurePatch& patch,
        bool skip_first_screenshot
)
{
    const auto procedure = BAASProcedure::find_procedure(procedure_name);
    if (!procedure) {
        BAAS_LOG_ERROR(kLog, "baas.procedure_not_found", "name", procedure_name);
        return;
    }
    SessionProcedureContext ctx(*this);
    procedure->implement(ctx, result, &patch, skip_first_screenshot);
}

BAAS_NAMESPACE_END
