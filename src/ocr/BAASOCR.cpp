#include "ocr/BAASOCR.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <utility>

#include "BAASGlobals.h"
#include "config/BAASGlobalSetting.h"
#include "config/BAASStaticConfig.h"
#include "ocr/OcrUtils.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::size_t utf8_sequence_length(unsigned char lead) noexcept
{
    if (lead <= 0x7FU) {
        return 1;
    }
    if (lead >= 0xC0U && lead <= 0xDFU) {
        return 2;
    }
    if (lead >= 0xE0U && lead <= 0xEFU) {
        return 3;
    }
    if (lead >= 0xF0U && lead <= 0xF7U) {
        return 4;
    }
    return 0;
}

bool is_utf8_continuation(unsigned char byte) noexcept
{
    return (byte & 0xC0U) == 0x80U;
}

} // namespace

BAASOCR& BAASOCR::shared()
{
    static BAASOCR instance;
    return instance;
}

BAASOCR::~BAASOCR()
{
    shutdown();
}

void BAASOCR::shutdown()
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    release_all_locked();
    disable_thread_pool_locked();
}

void BAASOCR::enable_thread_pool(unsigned int thread_count)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (pool_ != nullptr) {
        pool_->shutdown();
        pool_.reset();
    }
    const int worker_count = thread_count > 0 ? static_cast<int>(thread_count) : 1;
    pool_ = std::make_unique<ThreadPool>(worker_count);
    pool_->init();
    thread_pool_enabled_ = true;
}

void BAASOCR::disable_thread_pool()
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    disable_thread_pool_locked();
}

void BAASOCR::disable_thread_pool_locked()
{
    thread_pool_enabled_ = false;
    if (pool_ != nullptr) {
        pool_->shutdown();
        pool_.reset();
    }
}

bool BAASOCR::is_thread_pool_enabled() const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return thread_pool_enabled_ && pool_ != nullptr;
}

void BAASOCR::update_valid_languages()
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    valid_languages_.clear();
    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->sub_title("OCR Valid Languages");
    }
    if (static_config == nullptr) {
        return;
    }
    const auto j = static_config->get<nlohmann::json>("/ocr_model_name", nlohmann::json::object());
    for (const auto& item : j.items()) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASInfo(item.key());
        }
        valid_languages_.push_back(item.key());
    }
}

bool BAASOCR::is_valid_language(const std::string& language) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return std::find(valid_languages_.begin(), valid_languages_.end(), language) != valid_languages_.end();
}

bool BAASOCR::language_inited(const std::string& language) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return ocr_map_.find(language) != ocr_map_.end();
}

int BAASOCR::init_single_locked(
        const std::string& language,
        int gpu_id,
        int num_thread,
        bool enable_cpu_memory_arena,
        PendingModelBatch& pending
)
{
    if (ocr_map_.find(language) != ocr_map_.end()) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASInfo("Ocr [ " + language + " ] already inited");
        }
        return 2;
    }

    if (std::find(valid_languages_.begin(), valid_languages_.end(), language) == valid_languages_.end()) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Invalid language : " + language);
        }
        return 0;
    }

    const std::string key = "/ocr_model_name/" + language + "/";
    const std::string det = static_config->getString(key + "det", "");
    const std::string cls = static_config->getString(key + "cls", "");
    const std::string rec = static_config->getString(key + "rec", "");
    const std::string dict = static_config->getString(key + "dict", "");

    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->sub_title("OCR Init");
        BAASGlobalLogger->BAASInfo("language: " + language);
        BAASGlobalLogger->BAASInfo("Det     : " + det);
        BAASGlobalLogger->BAASInfo("Cls     : " + cls);
        BAASGlobalLogger->BAASInfo("Rec     : " + rec);
        BAASGlobalLogger->BAASInfo("Key     : " + dict);
        BAASGlobalLogger->BAASInfo("GPU ID      : " + std::to_string(gpu_id));
        BAASGlobalLogger->BAASInfo("Num Thread  : " + std::to_string(num_thread));
        BAASGlobalLogger->BAASInfo("Memory Pool : " + std::to_string(enable_cpu_memory_arena));
    }

    const std::filesystem::path det_full = BAAS_OCR_MODEL_DIR / det;
    const std::filesystem::path cls_full = BAAS_OCR_MODEL_DIR / cls;
    const std::filesystem::path rec_full = BAAS_OCR_MODEL_DIR / rec;
    const std::filesystem::path dict_full = BAAS_OCR_MODEL_DIR / dict;
    const std::string rec_joined = CrnnNet::model_key_joined_path(rec_full, dict_full);

    auto [db_net, db_created] = db_cache_.get_or_create(det_full.string(), [&]() {
        auto net = std::make_shared<DbNet>();
        net->configure(det_full, gpu_id, num_thread, enable_cpu_memory_arena);
        return net;
    });
    if (db_created) {
        pending.db_nets.push_back(db_net);
    } else if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->BAASInfo("Det Already Inited");
    }

    auto [angle_net, angle_created] = angle_cache_.get_or_create(cls_full.string(), [&]() {
        auto net = std::make_shared<AngleNet>();
        net->configure(cls_full, gpu_id, num_thread, enable_cpu_memory_arena);
        return net;
    });
    if (angle_created) {
        pending.angle_nets.push_back(angle_net);
    } else if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->BAASInfo("Cls Already Inited");
    }

    auto [crnn_net, crnn_created] = crnn_cache_.get_or_create(rec_joined, [&]() {
        auto net = std::make_shared<CrnnNet>();
        net->configure(rec_full, dict_full, gpu_id, num_thread, enable_cpu_memory_arena);
        return net;
    });
    if (crnn_created) {
        pending.crnn_nets.push_back(crnn_net);
    } else if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->BAASInfo("Rec Already Inited");
    }

    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->BAASInfo("DBNet    : " + det);
        BAASGlobalLogger->BAASInfo("Use count: " + std::to_string(db_net.use_count()));
        BAASGlobalLogger->BAASInfo("AngleNet : " + cls);
        BAASGlobalLogger->BAASInfo("Use count: " + std::to_string(angle_net.use_count()));
        BAASGlobalLogger->BAASInfo("CrnnNet  : " + rec);
        BAASGlobalLogger->BAASInfo("Use count: " + std::to_string(crnn_net.use_count()));
    }

    auto ocr_lite = std::make_unique<OcrLite>();
    ocr_lite->set_nets(std::move(db_net), std::move(angle_net), std::move(crnn_net));
    ocr_map_[language] = std::move(ocr_lite);
    return 1;
}

std::vector<int> BAASOCR::init(
        const std::vector<std::string>& languages,
        std::optional<int> gpu_id,
        std::optional<int> num_thread,
        std::optional<bool> enable_cpu_memory_arena
)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!gpu_id.has_value()) {
        gpu_id = global_setting != nullptr ? global_setting->ocr_gpu_id() : -1;
    }
    if (!num_thread.has_value()) {
        num_thread = global_setting != nullptr ? global_setting->ocr_num_thread() : 4;
    }
    if (!enable_cpu_memory_arena.has_value()) {
        enable_cpu_memory_arena =
                global_setting != nullptr ? global_setting->ocr_enable_cpu_memory_arena() : false;
    }

    PendingModelBatch pending;
    std::vector<std::string> newly_added_languages;
    std::vector<int> res;
    res.reserve(languages.size());

    for (const auto& lang : languages) {
        const int code = init_single_locked(
                lang,
                *gpu_id,
                *num_thread,
                *enable_cpu_memory_arena,
                pending
        );
        if (code == 1) {
            newly_added_languages.push_back(lang);
        }
        res.push_back(code);
    }

    try {
        if (thread_pool_enabled_ && pool_ != nullptr) {
            std::vector<std::future<void>> tasks;
            tasks.reserve(
                    pending.db_nets.size() + pending.angle_nets.size() + pending.crnn_nets.size()
            );
            for (const auto& net : pending.db_nets) {
                std::weak_ptr<DbNet> weak_net = net;
                tasks.push_back(pool_->submit([weak_net]() {
                    if (auto locked = weak_net.lock()) {
                        locked->initModel();
                    }
                }));
            }
            for (const auto& net : pending.angle_nets) {
                std::weak_ptr<AngleNet> weak_net = net;
                tasks.push_back(pool_->submit([weak_net]() {
                    if (auto locked = weak_net.lock()) {
                        locked->initModel();
                    }
                }));
            }
            for (const auto& net : pending.crnn_nets) {
                std::weak_ptr<CrnnNet> weak_net = net;
                tasks.push_back(pool_->submit([weak_net]() {
                    if (auto locked = weak_net.lock()) {
                        locked->initModel();
                    }
                }));
            }
            std::exception_ptr first_error;
            for (auto& task : tasks) {
                try {
                    task.get();
                } catch (...) {
                    if (!first_error) {
                        first_error = std::current_exception();
                    }
                }
            }
            if (first_error) {
                std::rethrow_exception(first_error);
            }
        } else {
            for (const auto& net : pending.db_nets) {
                net->initModel();
            }
            for (const auto& net : pending.angle_nets) {
                net->initModel();
            }
            for (const auto& net : pending.crnn_nets) {
                net->initModel();
            }
        }
    } catch (...) {
        for (const auto& lang : newly_added_languages) {
            ocr_map_.erase(lang);
        }
        pending.db_nets.clear();
        pending.angle_nets.clear();
        pending.crnn_nets.clear();
        db_cache_.try_release_all();
        angle_cache_.try_release_all();
        crnn_cache_.try_release_all();
        throw;
    }

    return res;
}

bool BAASOCR::release_single_locked(const std::string& language)
{
    auto it = ocr_map_.find(language);
    if (it == ocr_map_.end()) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Language " + language + " not exist.");
        }
        return false;
    }

    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->sub_title("OCR Release : " + language);
    }

    const std::string db_key = it->second->db_model_key();
    const std::string angle_key = it->second->angle_model_key();
    const std::string crnn_key = it->second->crnn_model_key();

    it->second->release_nets();
    ocr_map_.erase(it);

    if (!db_key.empty()) {
        db_cache_.try_release(db_key);
    }
    if (!angle_key.empty()) {
        angle_cache_.try_release(angle_key);
    }
    if (!crnn_key.empty()) {
        crnn_cache_.try_release(crnn_key);
    }
    return true;
}

bool BAASOCR::release(const std::string& language)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    return release_single_locked(language);
}

std::vector<bool> BAASOCR::release(const std::vector<std::string>& languages)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    std::vector<bool> res;
    res.reserve(languages.size());
    for (const auto& lang : languages) {
        res.push_back(release_single_locked(lang));
    }
    return res;
}

void BAASOCR::release_all_locked()
{
    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->sub_title("OCR Lite Release All");
    }
    for (auto& [lang, ocr_lite] : ocr_map_) {
        if (ocr_lite != nullptr) {
            ocr_lite->release_nets();
        }
    }
    ocr_map_.clear();
    db_cache_.try_release_all();
    angle_cache_.try_release_all();
    crnn_cache_.try_release_all();
}

void BAASOCR::release_all()
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    release_all_locked();
}

void BAASOCR::get_text_boxes(
        const std::string& language,
        const cv::Mat& img,
        std::vector<TextBox>& result
) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto res = ocr_map_.find(language);
    if (res == ocr_map_.end()) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("OCR for " + language + " not init");
        }
        return;
    }
    res->second->get_text_boxes(img, result);
}

void BAASOCR::ocr(
        const std::string& language,
        const cv::Mat& img,
        OcrResult& result,
        BAASLogger* logger,
        const std::string& candidates
) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto res = ocr_map_.find(language);
    if (res == ocr_map_.end()) {
        if (logger != nullptr) {
            logger->BAASError("OCR for " + language + " not init");
        }
        return;
    }
    std::vector<std::string> unique_candidates;
    string_unique_utf8_characters(candidates, unique_candidates);

    if (logger != nullptr && !candidates.empty()) {
        std::string temp;
        BAASStringUtil::stringJoin(unique_candidates, "", temp);
        logger->BAASInfo("Ocr Candidates [ " + temp + " ]");
    }

    ThreadPool* active_pool = thread_pool_enabled_ ? pool_.get() : nullptr;
    result = res->second->detect(
            img,
            res->second->padding,
            res->second->maxSideLen,
            res->second->boxScoreThresh,
            res->second->boxThresh,
            res->second->unClipRatio,
            res->second->doAngle,
            res->second->mostAngle,
            unique_candidates,
            active_pool
    );
}

void BAASOCR::ocr_for_single_line(
        const std::string& language,
        const cv::Mat& img,
        TextLine& result,
        const std::string& log_content,
        BAASLogger* logger,
        const std::string& candidates
) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto res = ocr_map_.find(language);
    if (res == ocr_map_.end()) {
        if (logger != nullptr) {
            logger->BAASError("OCR language [ " + language + " ] not init.");
        }
        return;
    }
    std::vector<std::string> unique_candidates;
    string_unique_utf8_characters(candidates, unique_candidates);
    if (logger != nullptr && !candidates.empty()) {
        std::string temp;
        BAASStringUtil::stringJoin(unique_candidates, "", temp);
        logger->BAASInfo("Ocr Candidates [ " + temp + " ]");
    }

    ThreadPool* active_pool = thread_pool_enabled_ ? pool_.get() : nullptr;
    res->second->ocr_for_single_line(img, result, unique_candidates, active_pool);
    if (logger != nullptr) {
        std::string log = "Ocr ";
        if (!log_content.empty()) {
            log += "[ " + log_content + " ] ";
        }
        log += " : " + result.text;
        logger->BAASInfo(log);
        logger->BAASInfo("Time : " + std::to_string(static_cast<int>(result.time)) + "ms");
    }
}

void BAASOCR::test_ocr()
{
    std::vector<std::string> languages;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        languages.reserve(ocr_map_.size());
        for (const auto& [lang, _] : ocr_map_) {
            languages.push_back(lang);
        }
    }

    if (BAASGlobalLogger != nullptr) {
        BAASGlobalLogger->hr("Test OCR");
    }
    const std::filesystem::path base_path = BAAS_IMAGE_RESOURCE_DIR / "test_images";
    TextLine result;
    for (const auto& lang : languages) {
        const std::filesystem::path temp = base_path / (lang + ".png");
        if (!std::filesystem::exists(temp)) {
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASError("File not found : ");
                BAASGlobalLogger->Path(temp, 3);
            }
            continue;
        }
        cv::Mat img = cv::imread(temp.string());
        ocr_for_single_line(lang, img, result, lang, BAASGlobalLogger);
    }
}

void BAASOCR::ocrResult2json(
        const OcrResult& result,
        nlohmann::json& output,
        std::uint8_t options
)
{
    output.clear();
    output["dbNet_time"] = result.dbNetTime;
    output["full_detection_time"] = result.detectTime;
    output["str_res"] = result.strRes;
    output["text_list"] = nlohmann::json::array();

    for (const auto& textBlock : result.textBlocks) {
        if (textBlock.text.empty()) {
            continue;
        }
        nlohmann::json text;
        text["text"] = textBlock.text;
        if (options & 0b001) {
            text["angle_net"]["index"] = textBlock.angleIndex;
            text["angle_net"]["score"] = textBlock.angleScore;
            text["angle_net"]["time"] = std::round(textBlock.angleTime);
        }
        if (options & 0b010) {
            text["char_scores"] = textBlock.charScores;
        }
        if (options & 0b100) {
            text["position"] = nlohmann::json::array();
            text["position"].push_back({textBlock.boxPoint[0].x, textBlock.boxPoint[0].y});
            text["position"].push_back({textBlock.boxPoint[1].x, textBlock.boxPoint[1].y});
            text["position"].push_back({textBlock.boxPoint[2].x, textBlock.boxPoint[2].y});
            text["position"].push_back({textBlock.boxPoint[3].x, textBlock.boxPoint[3].y});
        }
        text["crnn_time"] = std::round(textBlock.crnnTime);
        output["text_list"].push_back(std::move(text));
    }
}

void BAASOCR::string_unique_utf8_characters(
        const std::string& text,
        std::vector<std::string>& output
)
{
    output.clear();
    if (text.empty()) {
        return;
    }

    const std::size_t n = text.size();
    output.reserve(n);
    std::size_t i = 0;
    while (i < n) {
        const auto lead = static_cast<unsigned char>(text[i]);
        const std::size_t seq_len = utf8_sequence_length(lead);
        if (seq_len == 0 || i + seq_len > n) {
            ++i;
            continue;
        }
        bool valid = true;
        for (std::size_t k = 1; k < seq_len; ++k) {
            if (!is_utf8_continuation(static_cast<unsigned char>(text[i + k]))) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            ++i;
            continue;
        }
        output.emplace_back(text.substr(i, seq_len));
        i += seq_len;
    }

    std::sort(output.begin(), output.end());
    output.erase(std::unique(output.begin(), output.end()), output.end());
}

BAAS_NAMESPACE_END
