#include "cli/OcrCommand.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "BAASGlobals.h"
#include "BAASLogger.h"
#include "BAAS_version.h"
#include "cli/OcrConnection.h"
#include "config/BAASStaticConfig.h"
#include "ocr_server/LocalOcrBackend.h"
#include "ocr/BAASOCR.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void prepare_language(const std::string& lang, int gpu_id)
{
    if (BAASOCR::shared().init({lang}, gpu_id).at(0) == 0) {
        throw std::runtime_error("OCR language unavailable");
    }
}

int run_suite(const CliRequest& request, const std::string& selected, int gpu_id)
{
    static const std::map<std::string, std::string> samples = {
        {"en-us", "I love Aris"},
        {"ja-jp", "アリスが大好きです"},
        {"ko-kr", "나는 앨리스를 사랑한대"},
        {"zh-cn", "我爱爱丽丝"},
        {"zh-tw", "我愛愛麗絲"}
    };
    if (selected != "all" && !samples.contains(selected)) {
        throw std::invalid_argument("Unsupported test language");
    }
    const auto start = Clock::now();
    try {
        init_path(RuntimePaths::resolve_project_dir(utf8_to_path(request.value("--project-dir"))));
        static_config = BAASStaticConfig::getStaticConfig();
        BAASOCR::shared().update_valid_languages();
    } catch (const std::exception&) {
        const nlohmann::json failure = {
            {"schema_version", 1}, {"protocol_version", 1}, {"version", BAAS_VERSION},
            {"commit", GIT_HASH}, {"platform", BAAS_PLATFORM_ID}, {"provider", nullptr},
            {"suite_id", "ocr-models-v2.0.0-five-v1"}, {"ok", false},
            {"results", nlohmann::json::array()}, {"total_ms", elapsed_ms(start)}, {"error_code", "OCR_SETUP"}
        };
        std::cout << failure.dump() << '\n';
        return 1;
    }
    bool success = true;
    std::set<std::string> detectors;
    auto results = nlohmann::json::array();
    for (const auto& [lang, expected] : samples) {
        if (selected != "all" && selected != lang) {
            continue;
        }
        const auto file = lang + ".png";
        const auto path = BAAS_OCR_MODEL_DIR / "test_images" / file;
        nlohmann::json row = {
            {"lang", lang}, {"sample", file}, {"expected", expected},
            {"actual", nullptr}, {"ok", false}, {"error_code", nullptr}
        };
        auto timer = Clock::now();
        try {
            prepare_language(lang, gpu_id);
            timer = Clock::now();
            const auto image = read_bgr_image(path);
            const auto detector = static_config->getString("/ocr_model_name/" + lang + "/det", "");
            if (detector.empty()) {
                throw std::runtime_error("Missing detector");
            }
            if (!detectors.contains(detector)) {
                std::vector<TextBox> boxes;
                BAASOCR::shared().get_text_boxes(lang, image, boxes);
                if (!BAASOCR::shared().det_model_loaded(lang)) {
                    throw std::runtime_error("Detector not loaded");
                }
                detectors.insert(detector);
            }
            TextLine result;
            BAASOCR::shared().ocr_for_single_line(lang, image, result);
            row["actual"] = result.text;
            if (result.text == expected) {
                row["ok"] = true;
            } else {
                row["error_code"] = "TEXT_MISMATCH";
            }
        } catch (const std::exception&) {
            row["error_code"] = std::filesystem::is_regular_file(path) ? "OCR_FAILURE" : "SAMPLE_MISSING";
        }
        row["elapsed_ms"] = elapsed_ms(timer);
        success = success && row.at("ok").get<bool>();
        results.push_back(std::move(row));
    }
    const nlohmann::json report = {
        {"schema_version", 1}, {"protocol_version", 1}, {"version", BAAS_VERSION},
        {"commit", GIT_HASH}, {"platform", BAAS_PLATFORM_ID}, {"provider", gpu_id < 0 ? "cpu" : "cuda"},
        {"suite_id", "ocr-models-v2.0.0-five-v1"}, {"ok", success},
        {"results", std::move(results)}, {"total_ms", elapsed_ms(start)}
    };
    std::cout << report.dump() << '\n';
    return success ? 0 : 1;
}

} // namespace

int run_ocr_command(const CliRequest& request)
{
    const bool suite = request.command == CliCommand::OCR_TEST;
    const auto lang = request.value("--lang", suite ? "all" : "");
    const int gpu_id = request.number("--gpu-id", -1, -1, 65535);
#ifndef __CUDA__
    if (gpu_id >= 0) {
        throw std::invalid_argument("CUDA is unavailable in this build");
    }
#endif
    if (!suite && (lang.empty() || !request.options.contains("--image"))) {
        throw std::invalid_argument("ocr run requires --lang and --image");
    }
    BAASLogger::set_global_mode(LoggerMode::NULL_SINK);
    if (suite) {
        return run_suite(request, lang, gpu_id);
    }
    auto backend = connect_ocr(request);
    if (backend) {
        if (request.options.contains("--gpu-id")) {
            throw std::invalid_argument("Remote GPU selection is managed by the server");
        }
        backend->init_languages({lang});
    } else {
        init_path(RuntimePaths::resolve_project_dir(utf8_to_path(request.value("--project-dir"))));
        static_config = BAASStaticConfig::getStaticConfig();
        BAASOCR::shared().update_valid_languages();
        prepare_language(lang, gpu_id);
        backend = std::make_unique<LocalOcrBackend>();
    }
    const auto image = read_bgr_image(utf8_to_path(request.value("--image")));
    const auto candidates = request.value("--candidates");
    nlohmann::json output;
    std::string text;
    if (request.options.contains("--single-line")) {
        const auto line = backend->ocr_for_single_line(lang, image, candidates);
        text = line.text;
        output = {{"text", text}, {"char_scores", line.charScores}, {"ocr_time", line.time}};
    } else {
        const auto result = backend->ocr(lang, image, candidates);
        text = result.strRes;
        BAASOCR::ocrResult2json(result, output);
    }
    std::cout << (request.options.contains("--json") ? output.dump() : text) << '\n';
    return 0;
}

BAAS_NAMESPACE_END
