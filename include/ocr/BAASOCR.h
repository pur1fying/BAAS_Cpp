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

#include "BAASLogger.h"
#include "ThreadPool.h"
#include "ocr/AngleNet.h"
#include "ocr/CrnnNet.h"
#include "ocr/DbNet.h"
#include "ocr/OcrLite.h"
#include "ocr/OcrStruct.h"
#include "ocr/SharedModelCache.h"

BAAS_NAMESPACE_BEGIN

class BAASOCR {
public:
    BAASOCR() = default;
    ~BAASOCR();

    BAASOCR(const BAASOCR&) = delete;
    BAASOCR& operator=(const BAASOCR&) = delete;

    static BAASOCR& shared();

    void shutdown();

    void enable_thread_pool(unsigned int thread_count = 4);

    void disable_thread_pool();

    [[nodiscard]] bool is_thread_pool_enabled() const;

    void update_valid_languages();

    [[nodiscard]] bool is_valid_language(const std::string& language) const;

    [[nodiscard]] bool language_inited(const std::string& language) const;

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
            BAASLogger* logger = nullptr,
            const std::string& candidates = std::string()
    ) const;

    void ocr_for_single_line(
            const std::string& language,
            const cv::Mat& img,
            TextLine& result,
            const std::string& log_content = "",
            BAASLogger* logger = nullptr,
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
        std::vector<std::shared_ptr<DbNet>> db_nets;
        std::vector<std::shared_ptr<AngleNet>> angle_nets;
        std::vector<std::shared_ptr<CrnnNet>> crnn_nets;
    };

    int init_single_locked(
            const std::string& language,
            int gpu_id,
            int num_thread,
            bool enable_cpu_memory_arena,
            PendingModelBatch& pending
    );

    bool release_single_locked(const std::string& language);

    void release_all_locked();

    void disable_thread_pool_locked();

    mutable std::shared_mutex mutex_;
    std::vector<std::string> valid_languages_;
    std::map<std::string, std::unique_ptr<OcrLite>> ocr_map_;
    SharedModelCache<DbNet> db_cache_;
    SharedModelCache<AngleNet> angle_cache_;
    SharedModelCache<CrnnNet> crnn_cache_;
    std::unique_ptr<ThreadPool> pool_;
    bool thread_pool_enabled_ = false;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_BAASOCR_H_
