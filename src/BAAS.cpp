#include "BAAS.h"

#include <fstream>
#include <mutex>

#include "BAASGlobals.h"
#include "feature/BAASFeature.h"
#include "ocr/BAASOCR.h"
#include "procedure/BAASProcedure.h"
#include "utils/BAASChronoUtil.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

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

    [[nodiscard]] BAASLogger* logger() const noexcept override
    {
        return session_.get_logger();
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

BAAS::BAAS(std::string& config_name)
{
    logger = BAASLogger::get(config_name);
    logger->hr("BAAS Instance [ " + config_name + " ]");

    std::filesystem::path temp = std::filesystem::path(config_name) / "config.json";

    config = new BAASUserConfig(temp);
    config->update_name();
    config->config_update();
    config->save();

    flag_run = true;

    script_show_image_compare_log = config->script_show_image_compare_log();
    logger->BAASInfo("Show compare image log: " + std::to_string(script_show_image_compare_log));

    connection = new BAASConnection(config);

    screenshot = new BAASScreenshot(config->screenshot_method(), connection, config->screenshot_interval());
    logger->BAASInfo("Screenshot method: " + config->screenshot_method());
    screen_ratio = screenshot->get_screen_ratio();

    control = new BAASControl(config->control_method(), screen_ratio, connection);

    server = connection->get_server();
    language = connection->get_language();
    image_resource_prefix = server + "." + language + ".";
    rgb_feature_key = server + "_" + language;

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
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    return feature_cache_.appear(feature_name, output, show_log);
}

bool BAAS::feature_appear(const std::string& feature_name)
{
    FeatureMatchResult output;
    return feature_appear(feature_name, output, script_show_image_compare_log);
}

void BAAS::reset_feature(const std::string& name)
{
    feature_cache_.reset_feature(name);
}

void BAAS::reset_all_feature()
{
    feature_cache_.reset_all();
}

void BAAS::update_screenshot_array()
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    screenshot->screenshot(latest_screenshot);
    feature_cache_.set_screenshot(latest_screenshot);
}

void BAAS::i_update_screenshot_array()
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    screenshot->immediate_screenshot(latest_screenshot);
    feature_cache_.set_screenshot(latest_screenshot);
}

void BAAS::get_latest_screenshot_clone(cv::Mat& img)
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    img = latest_screenshot.clone();
}

void BAAS::get_latest_screenshot(cv::Mat& img)
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    img = latest_screenshot;
}

void BAAS::set_latest_screenshot(cv::Mat& img)
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    latest_screenshot = img;
    feature_cache_.set_screenshot(latest_screenshot);
}

void BAAS::get_latest_screenshot(
        cv::Mat& img,
        const BAASRectangle& region
)
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    img = BAASImageUtil::crop(latest_screenshot, region);
}

bool BAAS::has_screenshot() const
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    return !latest_screenshot.empty();
}

void BAAS::wait_region_static(
        const BAASRectangle& region,
        double frame_diff_ratio,
        double min_static_time,
        int min_frame_cnt,
        double max_execute_time
)
{
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }

    cv::Mat last_frame;
    cv::Mat this_frame;
    cv::Mat last_frame_gray;
    cv::Mat this_frame_gray;
    cv::Mat diff;
    int static_frame_cnt = 0;
    long long needed_static_time = static_cast<long long>(min_static_time * 1000.0);
    long long start_time = BAASChronoUtil::getCurrentTimeMS();
    long long static_start_time = start_time;
    long long exe_time = static_cast<long long>(max_execute_time * 1000.0);
    get_latest_screenshot(last_frame, region);

    int diff_pixel_cnt =
            static_cast<int>(static_cast<double>(region.width() * region.height()) * (1.0 - frame_diff_ratio));
    while (flag_run) {
        long long this_round_time = BAASChronoUtil::getCurrentTimeMS();
        if (this_round_time - start_time >= exe_time) {
            throw RequestHumanTakeOver("Wait region static timeout");
        }
        if (this_round_time - static_start_time >= needed_static_time &&
            static_frame_cnt >= min_frame_cnt) {
            break;
        }
        update_screenshot_array();
        get_latest_screenshot(this_frame, region);
        cv::cvtColor(last_frame, last_frame_gray, cv::COLOR_BGR2GRAY);
        cv::cvtColor(this_frame, this_frame_gray, cv::COLOR_BGR2GRAY);
        cv::absdiff(last_frame_gray, this_frame_gray, diff);
        int diff_cnt = cv::countNonZero(diff);
        if (diff_cnt <= diff_pixel_cnt) {
            ++static_frame_cnt;
        } else {
            static_frame_cnt = 0;
            static_start_time = BAASChronoUtil::getCurrentTimeMS();
        }
        last_frame = this_frame.clone();
    }
}

void BAAS::get_each_round_type(std::vector<int>& round_type)
{
    round_type.clear();
    BAASPoint center(62, 89);
    int r = 40;
    int last_type = -1;
    int pixel_cnt = 0;
    for (int i = 0; i <= 359; ++i) {
        BAASPoint p = center.rotate(r, i);
        std::optional<int> type = point2type(p);
        if (type.has_value()) {
            if (*type == 0) {
                last_type = 0;
                continue;
            }
            if (last_type == *type) {
                ++pixel_cnt;
                if (pixel_cnt == 4) {
                    round_type.push_back(*type);
                }
            } else {
                last_type = *type;
                pixel_cnt = 1;
            }
        }
    }
}

std::optional<int> BAAS::point2type(const BAASPoint& point)
{
    if (judge_rgb_range(point, {26, 30, 59}, {66, 70, 99})) {
        return 0;
    }
    if (judge_rgb_range(point, {222, 33, 112}, {255, 73, 152})) {
        return 1;
    }
    if (judge_rgb_range(point, {0, 113, 200}, {50, 153, 255})) {
        return 2;
    }
    if (judge_rgb_range(point, {235, 147, 26}, {255, 187, 66})) {
        return 3;
    }
    return std::nullopt;
}

bool BAAS::judge_rgb_range(
        const BAASPoint& point,
        const cv::Vec3b& min,
        const cv::Vec3b& max
)
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    return BAASImageUtil::judge_rgb_range(latest_screenshot, point, min, max, screen_ratio);
}

void BAAS::ocr_for_single_line(
        const std::string& language_code,
        TextLine& result,
        const BAASRectangle& region,
        const std::string& log_content,
        const std::string& candidates
)
{
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    cv::Mat roi_img;
    screenshot_cut(region, roi_img);
    baas_ocr->ocr_for_single_line(language_code, roi_img, result, log_content, logger, candidates);
}

void BAAS::screenshot_cut(
        const BAASRectangle& region,
        cv::Mat& output
)
{
    std::lock_guard<std::recursive_mutex> lock(feature_cache_.mutex());
    int x1 = static_cast<int>(region.ul.x * screen_ratio);
    int y1 = static_cast<int>(region.ul.y * screen_ratio);
    int x2 = static_cast<int>(region.lr.x * screen_ratio);
    int y2 = static_cast<int>(region.lr.y * screen_ratio);
    BAASImageUtil::crop(latest_screenshot, x1, y1, x2, y2).copyTo(output);
}

void BAAS::ocr(
        const std::string& language_code,
        OcrResult& result,
        const BAASRectangle& region,
        const std::string& candidates
)
{
    if (!flag_run) {
        throw HumanTakeOverError("Flag Run turned to false manually");
    }
    cv::Mat roi_img;
    screenshot_cut(region, roi_img);
    baas_ocr->ocr(language_code, roi_img, result, logger, candidates);
}

void BAAS::check_config(std::string& config_name)
{
    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->sub_title("Config Check");
        BAASGlobalLogger->BAASInfo("Name : " + config_name);
    }
    std::filesystem::path config_dir = BAAS_CONFIG_DIR / config_name;
    if (!std::filesystem::exists(config_dir)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASInfo("Config Dir Not Exist");
        }
        std::filesystem::create_directories(config_dir);
        write_all_default_config(config_dir);
    } else {
        check_user_config(config_name);
    }
}

void BAAS::write_all_default_config(const std::filesystem::path& dir)
{
    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->sub_title("Write All Default Config");
    }
    std::ofstream ofs(dir / "config.json");
    ofs << config_template->get_config().dump(4);
}

void BAAS::check_user_config(const std::string& config_name)
{
    std::filesystem::path user_config_path = BAAS_CONFIG_DIR / config_name / "config.json";
    bool write_default = false;
    if (!std::filesystem::exists(user_config_path)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASInfo("User Config Not Exist");
        }
        write_default = true;
    } else {
        std::ifstream file(user_config_path);
        if (!nlohmann::json::accept(file)) {
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASWarn("User Config Invalid");
            }
            write_default = true;
        }
    }
    if (write_default) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->sub_title("Write Default User Config");
        }
        std::ofstream ofs(user_config_path);
        ofs << config_template->get_config().dump(4);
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
    if (!BAASProcedure::contains(procedure_name)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Procedure [ " + procedure_name + " ] not found");
        }
        return;
    }
    SessionProcedureContext ctx(*this);
    BAASProcedure::get_procedure(procedure_name).implement(ctx, result, nullptr, skip_first_screenshot);
}

void BAAS::solve_procedure(
        const std::string& procedure_name,
        ProcedureResult& result,
        const ProcedurePatch& patch,
        bool skip_first_screenshot
)
{
    if (!BAASProcedure::contains(procedure_name)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Procedure [ " + procedure_name + " ] not found");
        }
        return;
    }
    SessionProcedureContext ctx(*this);
    BAASProcedure::get_procedure(procedure_name).implement(ctx, result, &patch, skip_first_screenshot);
}

BAAS::~BAAS()
{
    delete screenshot;
    delete control;
    delete config;
    delete connection;
}

BAAS_NAMESPACE_END
