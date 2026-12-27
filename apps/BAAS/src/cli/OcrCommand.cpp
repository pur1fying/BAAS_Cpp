#include "cli/OcrCommand.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "BAASGlobals.h"
#include "BAAS_version.h"
#include "RuntimePaths.h"
#include "cli/OcrConnection.h"
#include "config/BAASOcrRuntimeSettings.h"
#include "config/BAASStaticConfig.h"
#include "ocr/BAASOCR.h"
#include "ocr_server/LocalOcrBackend.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

using Clock = std::chrono::steady_clock;

struct LocalOcrScopeGuard {
    bool active = false;

    ~LocalOcrScopeGuard() noexcept
    {
        if (active) {
            try {
                BAASOCR::shared().shutdown();
                BAASStaticConfig::reset();
            } catch (...) {
            }
        }
    }
};

double elapsed_ms(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void init_local_ocr(const std::string& project_dir, LocalOcrScopeGuard& ocr_guard)
{
    const auto resolved = RuntimePaths::resolve_project_dir(
            BAASTextUtil::utf8_to_path(project_dir)
    );
    init_path(resolved);
    ocr_guard.active = true;
    (void)BAASStaticConfig::get_shared();
    const auto settings = BAASOcrRuntimeSettings::load_or_default(runtime_paths());
    if (settings.loaded_from_file) {
        BAASOCR::shared().set_runtime_settings(settings);
    }
    BAASOCR::shared().update_valid_languages();
}

void prepare_language(const std::string& lang, int gpu_id)
{
    if (BAASOCR::shared().init({lang}, gpu_id).at(0) == 0) {
        throw std::runtime_error("OCR language unavailable");
    }
}

void validate_gpu_availability(int gpu_id)
{
#ifndef __CUDA__
    if (gpu_id >= 0) {
        throw std::invalid_argument("CUDA is unavailable in this build");
    }
#else
    (void)gpu_id;
#endif
}

} // namespace

int run_ocr_test_command(const BAASOcrTestOptions& options)
{
    validate_gpu_availability(options.gpu_id);

    static const std::map<std::string, std::string> samples = {
        {"en-us", "I love Aris"},
        {"ja-jp", "アリスが大好きです"},
        {"ko-kr", "나는 앨리스를 사랑한대"},
        {"zh-cn", "我爱爱丽丝"},
        {"zh-tw", "我愛愛麗絲"}
    };
    const std::string& selected = options.lang.empty() ? std::string("all") : options.lang;
    if (selected != "all" && !samples.contains(selected)) {
        throw std::invalid_argument("Unsupported test language");
    }

    LocalOcrScopeGuard ocr_guard;
    const auto start = Clock::now();
    try {
        init_local_ocr(options.project.project_dir, ocr_guard);
    } catch (const std::exception&) {
        if (options.output.json) {
            const nlohmann::json failure = {
                {"schema_version", 1}, {"protocol_version", 1}, {"version", BAAS_VERSION},
                {"commit", GIT_HASH}, {"platform", BAAS_PLATFORM_ID}, {"provider", nullptr},
                {"suite_id", "ocr-models-v2.0.0-five-v1"}, {"ok", false},
                {"results", nlohmann::json::array()}, {"total_ms", elapsed_ms(start)}, {"error_code", "OCR_SETUP"}
            };
            std::cout << failure.dump() << '\n';
        } else {
            std::cout << "OCR test setup failed (OCR_SETUP)\n";
        }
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
            prepare_language(lang, options.gpu_id);
            timer = Clock::now();
            const auto image = read_bgr_image(path);
            const auto static_cfg = BAASStaticConfig::current_shared();
            const auto detector = static_cfg
                    ? static_cfg->getString("/ocr_model_name/" + lang + "/det", "")
                    : std::string{};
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

    const double total_ms = elapsed_ms(start);
    const std::string provider = options.gpu_id < 0 ? "cpu" : "cuda";
    if (options.output.json) {
        const nlohmann::json report = {
            {"schema_version", 1}, {"protocol_version", 1}, {"version", BAAS_VERSION},
            {"commit", GIT_HASH}, {"platform", BAAS_PLATFORM_ID}, {"provider", provider},
            {"suite_id", "ocr-models-v2.0.0-five-v1"}, {"ok", success},
            {"results", std::move(results)}, {"total_ms", total_ms}
        };
        std::cout << report.dump() << '\n';
    } else {
        for (const auto& row : results) {
            const bool row_ok = row.at("ok").get<bool>();
            std::cout << (row_ok ? "[PASS] " : "[FAIL] ")
                      << row.at("lang").get<std::string>()
                      << " (" << static_cast<int>(row.at("elapsed_ms").get<double>()) << " ms)";
            if (!row_ok && row.at("error_code").is_string()) {
                std::cout << " error=" << row.at("error_code").get<std::string>();
            }
            std::cout << '\n';
        }
        std::cout << "OCR test " << (success ? "PASSED" : "FAILED")
                  << " (provider=" << provider
                  << ", total_ms=" << static_cast<int>(total_ms) << ")\n";
    }
    return success ? 0 : 1;
}

int run_ocr_run_command(const BAASOcrRunOptions& options)
{
    validate_gpu_availability(options.gpu_id);
    if (options.lang.empty() || options.image.empty()) {
        throw std::invalid_argument("ocr run requires --lang and --image");
    }

    LocalOcrScopeGuard ocr_guard;
    auto backend = connect_ocr(options.ocr_client.server_url, options.ocr_client.runtime_file);
    if (backend) {
        if (options.has_gpu_id) {
            throw std::invalid_argument("Remote GPU selection is managed by the server");
        }
        backend->init_languages({options.lang});
    } else {
        init_local_ocr(options.project.project_dir, ocr_guard);
        prepare_language(options.lang, options.gpu_id);
        backend = std::make_unique<LocalOcrBackend>();
    }

    const auto image = read_bgr_image(BAASTextUtil::utf8_to_path(options.image));
    nlohmann::json output;
    std::string text;
    if (options.single_line) {
        const auto line = backend->ocr_for_single_line(options.lang, image, options.candidates);
        text = line.text;
        output = {{"text", text}, {"char_scores", line.charScores}, {"ocr_time", line.time}};
    } else {
        const auto result = backend->ocr(options.lang, image, options.candidates);
        text = result.strRes;
        BAASOCR::ocrResult2json(result, output);
    }
    std::cout << (options.output.json ? output.dump() : text) << '\n';
    return 0;
}

BAAS_NAMESPACE_END
