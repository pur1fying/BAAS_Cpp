#ifndef BAAS_CPP_OCR_BAASOCR_H_
#define BAAS_CPP_OCR_BAASOCR_H_

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/opencv.hpp>

#include "config/BAASOcrRuntimeSettings.h"
#include "inference/OrtSessionRunner.h"
#include "ocr/CrnnNet.h"
#include "ocr/DbNet.h"
#include "ocr/OcrLite.h"
#include "ocr/OcrStruct.h"
#include "ocr/SharedModelCache.h"

BAAS_NAMESPACE_BEGIN

struct BAASOcrInitDefaults {
    int gpu_id = -1;
    int num_thread = 6;
    bool enable_cpu_memory_arena = true;
};

class BAASOCR {
public:
    BAASOCR();
    ~BAASOCR();

    BAASOCR(const BAASOCR&) = delete;
    BAASOCR& operator=(const BAASOCR&) = delete;

    static BAASOCR& shared();

    void shutdown();

    void set_runtime_settings(const BAASOcrRuntimeSettings& settings);

    [[nodiscard]] BAASOcrInitDefaults resolved_init_defaults() const;

    void update_valid_languages();

    [[nodiscard]] bool is_valid_language(const std::string& language) const;

    [[nodiscard]] bool language_inited(const std::string& language) const;

    [[nodiscard]] bool det_model_loaded(const std::string& language) const;

    [[nodiscard]] bool any_degraded_to_cpu(std::string& reason_out) const;

    std::vector<int> init(
            const std::vector<std::string>& languages,
            std::optional<int> gpu_id = std::nullopt,
            std::optional<int> num_thread = std::nullopt,
            std::optional<bool> enable_cpu_memory_arena = std::nullopt
    );

    void release_all();

    bool release(const std::string& language);

    std::vector<bool> release(const std::vector<std::string>& languages);

    void test_ocr();

    void get_text_boxes(
            const std::string& language,
            const cv::Mat& img,
            std::vector<TextBox>& result
    ) const;

    void ocr(
            const std::string& language,
            const cv::Mat& img,
            OcrResult& result,
            const std::string& candidates = std::string()
    ) const;

    void ocr_for_single_line(
            const std::string& language,
            const cv::Mat& img,
            TextLine& result,
            const std::string& log_content = "",
            const std::string& candidates = std::string()
    ) const;

    static void ocrResult2json(
            const OcrResult& result,
            nlohmann::json& output,
            std::uint8_t options = 0b111
    );

    static void string_unique_utf8_characters(
            const std::string& text,
            std::vector<std::string>& output
    );

private:
    struct PendingModelBatch {
        std::vector<std::shared_ptr<CrnnNet>> crnn_nets;
    };

    [[nodiscard]] BAASOcrInitDefaults resolved_init_defaults_locked() const;

    int init_single_locked(
            const std::string& language,
            int gpu_id,
            int num_thread,
            bool enable_cpu_memory_arena,
            PendingModelBatch& pending
    );

    bool release_single_locked(const std::string& language);

    void release_all_locked();

    mutable std::shared_mutex mutex_;
    std::vector<std::string> valid_languages_;
    std::map<std::string, std::unique_ptr<OcrLite>> ocr_map_;
    SharedModelCache<DbNet> db_cache_;
    SharedModelCache<CrnnNet> crnn_cache_;
    std::optional<BAASOcrRuntimeSettings> runtime_settings_;
    OrtShutdownHookGuard ort_shutdown_guard_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_BAASOCR_H_
