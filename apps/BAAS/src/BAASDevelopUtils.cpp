#include "BAASDevelopUtils.h"

#include <algorithm>
#include <random>
#include <regex>
#include <vector>

#include "BAAS.h"
#include "BAASGlobals.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASChronoUtil.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("tools.develop");

} // namespace

void BAASDevelopUtils::shotStudentSkill(
        BAAS* baas,
        const std::filesystem::path& output_skill_dir,
        const std::string& name,
        const BAASRectangle& r,
        int type
)
{
    if (output_skill_dir.empty()) {
        throw PathError("output_skill_dir must not be empty.");
    }
    std::filesystem::path target_dir = output_skill_dir;
    if (type == SKILL_FULL) {
        target_dir /= "active";
    } else if (type == SKILL_LEFT) {
        target_dir /= "l_inactive";
    } else if (type == SKILL_RIGHT) {
        target_dir /= "r_inactive";
    }
    const ScreenshotFrame frame = baas->latest_frame();
    const cv::Mat cropped = frame.crop_canonical_1280(r);
    BAASImageUtil::save(cropped, name, target_dir.string(), true);
}

void BAASDevelopUtils::extract_image_rgb_range(
        const cv::Mat& img,
        const std::string& name,
        const BAASRectangle& r,
        const cv::Scalar& min_,
        const cv::Scalar& max_,
        std::uint8_t cut_edge
)
{
    cv::Mat im = img.clone();
    BAASImageUtil::filter_region_rgb(im, r, min_, max_);
    BAASRectangle region = r;
    if (cut_edge) {
        std::vector<int> rg;
        BAASImageUtil::crop_edge(im, 0b1111, rg, {0, 0, 0}, {0, 0, 0}, im);
        BAAS_LOG_INFO(
                kLog,
                "develop.crop_edge",
                "top",
                rg[0],
                "bottom",
                rg[1],
                "left",
                rg[2],
                "right",
                rg[3]
        );
        region.ul.x += rg[2];
        region.ul.y += rg[0];
        region.lr.x -= rg[3];
        region.lr.y -= rg[1];
    }
    BAAS_LOG_INFO(
            kLog,
            "develop.extract_rgb_range",
            "region",
            region.to_string(),
            "width",
            im.cols,
            "height",
            im.rows
    );
    cv::imwrite(name + ".png", im);
}

void BAASDevelopUtils::fight_screenshot_extract(
        BAAS* baas,
        const screenshot_extract_params& params
)
{
    std::filesystem::path folder = params.img_folder;
    if (!std::filesystem::exists(folder)) {
        BAAS_LOG_ERROR(kLog, "develop.extract_folder_missing", "path", folder);
        throw PathError("Expected Path Not Exist.");
    }

    int next_index = get_next_image_index(folder);

    baas->solve_procedure("UI-FROM_PAGE_formation_TO_PAGE_fighting", true);

    auto start_time_ms = BAASChronoUtil::getCurrentTimeMS();

    if (params.pre_wait > 0) {
        BAASChronoUtil::sleepMS(static_cast<int>(params.pre_wait * 1000));
    }

    std::vector<long long> timestamps;
    if (params.random) {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<> dis(0, static_cast<int>(params.duration * 1000));
        for (int i = 0; i < params.img_count; ++i) {
            timestamps.push_back(start_time_ms + dis(gen));
        }
    } else {
        auto itv = static_cast<long long>(params.interval * 1000);
        for (int i = 0; i < params.img_count; ++i) {
            timestamps.push_back(start_time_ms + i * itv);
        }
    }

    std::sort(timestamps.begin(), timestamps.end());

    for (int i = 0; i < params.img_count; ++i) {
        if (BAASChronoUtil::getCurrentTimeMS() < timestamps[i]) {
            BAASChronoUtil::sleepMS(static_cast<int>(timestamps[i] - BAASChronoUtil::getCurrentTimeMS()));
        }

        baas->i_update_screenshot_array();
        const ScreenshotFrame frame = baas->latest_frame();

        std::filesystem::path filename = folder / (std::to_string(next_index++) + ".png");
        cv::imwrite(filename.string(), frame.native());
        BAAS_LOG_INFO(
                kLog,
                "develop.screenshot_saved",
                "file",
                filename.filename(),
                "remaining",
                params.img_count - i
        );
    }
}

int BAASDevelopUtils::get_next_image_index(const std::filesystem::path& folder)
{
    std::regex pattern(R"((\d+)\.png)");
    int max_index = -1;

    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        if (!entry.is_regular_file()) {
            continue;
        }

        std::smatch match;
        std::string filename = entry.path().filename().string();
        if (std::regex_match(filename, match, pattern)) {
            int index = std::stoi(match[1]);
            max_index = std::max(max_index, index);
        }
    }

    // Return the next available sequential index.
    return max_index + 1;
}

BAAS_NAMESPACE_END
