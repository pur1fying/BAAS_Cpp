#include "BAASImageResource.h"

#include <format>
#include <mutex>
#include <utility>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "config/BAASConfig.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("resource.image");

constexpr const char* kSharedScope = "shared";

[[nodiscard]] std::string make_scope_key(
        const std::string& server,
        const std::string& language
)
{
    return server + "." + language;
}

} // namespace

BAASImageResource* resource = nullptr;

BAASImage::BAASImage(
        int ulx,
        int uly,
        int lrx,
        int lry,
        std::uint8_t dir
)
    : region(ulx, uly, lrx, lry),
      direction(dir)
{
}

BAASImage::BAASImage(
        const std::vector<int>& rg,
        std::uint8_t dir
)
{
    if (rg.size() != 4) {
        throw ValueError("BAASImage Region should be a vector of 4 integers");
    }
    region = {rg[0], rg[1], rg[2], rg[3]};
    direction = dir;
}

bool BAASImage::empty() const
{
    return image.empty();
}

std::string BAASImage::get_size() const
{
    return std::to_string(image.cols) + "x" + std::to_string(image.rows);
}

std::string BAASImage::get_mean_rgb() const
{
    return std::format(_vec3_format, mean_rgb[0], mean_rgb[1], mean_rgb[2]);
}

BAASImageResource* BAASImageResource::get_instance()
{
    static BAASImageResource singleton;
    return &singleton;
}

void BAASImageResource::get(
        const std::string& resource_pointer,
        cv::Mat& out
) const
{
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    auto it = images_.find(resource_pointer);
    if (it == images_.end()) {
        throw GetResourceError("Image Resource [ " + resource_pointer + " ] not exist.");
    }
    out = it->second.image;
}

void BAASImageResource::get(
        const std::string& resource_pointer,
        BAASImage& out
) const
{
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    auto it = images_.find(resource_pointer);
    if (it == images_.end()) {
        throw GetResourceError("Image Resource [ " + resource_pointer + " ] not exist.");
    }
    out = it->second;
}

void BAASImageResource::set(
        const std::string& server,
        const std::string& language,
        const std::string& group,
        const std::string& name,
        const BAASImage& res
)
{
    BAASImage prepared = res;
    if (!prepared.image.empty() && !prepared.has_non_black_cache) {
        BAASImageUtil::gen_not_black_region_mask(prepared.image, prepared.non_black_mask);
        prepared.non_black_mean_rgb = BAASImageUtil::get_region_not_black_mean_rgb(prepared.image);
        prepared.has_non_black_cache = true;
    }
    std::unique_lock<std::shared_mutex> lock(resource_mutex);
    images_[get_resource_pointer(server, language, group, name)] = std::move(prepared);
}

bool BAASImageResource::remove(const std::string& key)
{
    std::unique_lock<std::shared_mutex> lock(resource_mutex);
    auto it = images_.find(key);
    if (it == images_.end()) {
        return false;
    }
    images_.erase(it);
    return true;
}

void BAASImageResource::clear()
{
    std::lock_guard<std::mutex> load_lock(load_mutex_);
    std::unique_lock<std::shared_mutex> lock(resource_mutex);
    images_.clear();
    loaded_scopes_.clear();
}

void BAASImageResource::show() const
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    BAAS_LOG_DEBUG(kLog, "resource.image.list_start", "count", images_.size());
    for (const auto& [key, item] : images_) {
        BAAS_LOG_DEBUG(
                kLog,
                "resource.image.entry",
                "key",
                key,
                "resolution",
                item.get_size(),
                "region",
                item.region.to_string(),
                "direction",
                static_cast<int>(item.direction),
                "mean_rgb",
                item.get_mean_rgb()
        );
    }
}

bool BAASImageResource::is_loaded(const std::string& key) const
{
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    return images_.find(key) != images_.end();
}

bool BAASImageResource::is_scope_loaded(const std::string& scope) const
{
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    return loaded_scopes_.find(scope) != loaded_scopes_.end();
}

bool BAASImageResource::is_scope_loaded(
        const std::string& server,
        const std::string& language
) const
{
    return is_scope_loaded(make_scope_key(server, language));
}

void BAASImageResource::keys(std::vector<std::string>& out) const
{
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    out.clear();
    out.reserve(images_.size());
    for (const auto& [key, _] : images_) {
        out.push_back(key);
    }
}

bool BAASImageResource::resolve_key(
        const std::string& prefix,
        const std::string& group_and_name,
        std::string& out_key
) const
{
    const std::string primary = prefix + group_and_name;
    const std::string fallback = "shared." + group_and_name;
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    if (images_.find(primary) != images_.end()) {
        out_key = primary;
        return true;
    }
    if (images_.find(fallback) != images_.end()) {
        out_key = fallback;
        return true;
    }
    out_key = primary;
    return false;
}

void BAASImageResource::load_shared_locked()
{
    {
        std::shared_lock<std::shared_mutex> lock(resource_mutex);
        if (loaded_scopes_.find(kSharedScope) != loaded_scopes_.end()) {
            return;
        }
    }

    const std::filesystem::path shared_base = BAAS_IMAGE_RESOURCE_DIR / "shared";
    const std::filesystem::path info_path = shared_base / "image_info";
    if (!std::filesystem::exists(info_path)) {
        std::unique_lock<std::shared_mutex> lock(resource_mutex);
        loaded_scopes_.insert(kSharedScope);
        return;
    }

    // Stage all images locally before committing under unique_lock so failures never poison state.
    std::map<std::string, BAASImage> staged_images;
    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(info_path)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json_root(
                    "shared.",
                    "shared",
                    shared_base,
                    entry.path(),
                    staged_images
            );
        }
    }

    {
        std::unique_lock<std::shared_mutex> lock(resource_mutex);
        for (auto& [key, img] : staged_images) {
            images_.insert_or_assign(key, std::move(img));
        }
        loaded_scopes_.insert(kSharedScope);
    }

    BAAS_LOG_INFO(kLog, "resource.image.shared_loaded", "count", total_loaded);
}

void BAASImageResource::load_shared()
{
    {
        std::shared_lock<std::shared_mutex> lock(resource_mutex);
        if (loaded_scopes_.find(kSharedScope) != loaded_scopes_.end()) {
            return;
        }
    }

    std::lock_guard<std::mutex> load_lock(load_mutex_);
    load_shared_locked();
}

void BAASImageResource::load(
        const std::string& server,
        const std::string& language
)
{
    const std::string scope_key = make_scope_key(server, language);

    {
        std::shared_lock<std::shared_mutex> lock(resource_mutex);
        if (loaded_scopes_.find(kSharedScope) != loaded_scopes_.end() &&
            loaded_scopes_.find(scope_key) != loaded_scopes_.end()) {
            BAAS_LOG_DEBUG(kLog, "resource.image.already_loaded", "server", server, "language", language);
            return;
        }
    }

    // Hold load_mutex_ across both shared and scope loading so concurrent clear()
    // can never remove "shared" between the two commits.
    std::lock_guard<std::mutex> load_lock(load_mutex_);
    load_shared_locked();

    {
        std::shared_lock<std::shared_mutex> lock(resource_mutex);
        if (loaded_scopes_.find(scope_key) != loaded_scopes_.end()) {
            BAAS_LOG_DEBUG(kLog, "resource.image.already_loaded", "server", server, "language", language);
            return;
        }
    }

    BAAS_LOG_INFO(kLog, "resource.image.load_start", "server", server, "language", language);

    std::filesystem::path info_path;
    resource_path(server, language, "image_info", info_path);
    if (!std::filesystem::exists(info_path)) {
        BAAS_LOG_INFO(kLog, "resource.image.using_shared_only", "server", server, "language", language);
        std::unique_lock<std::shared_mutex> lock(resource_mutex);
        loaded_scopes_.insert(scope_key);
        return;
    }

    std::filesystem::path base_dir;
    resource_path(server, language, "", base_dir);
    const std::string key_prefix = scope_key + ".";

    // Load all scope files into a local staging map outside resource_mutex before atomic commit.
    std::map<std::string, BAASImage> staged_images;
    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(info_path)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json_root(
                    key_prefix,
                    scope_key,
                    base_dir,
                    entry.path(),
                    staged_images
            );
        }
    }

    {
        std::unique_lock<std::shared_mutex> lock(resource_mutex);
        for (auto& [key, img] : staged_images) {
            images_.insert_or_assign(key, std::move(img));
        }
        loaded_scopes_.insert(scope_key);
    }

    BAAS_LOG_INFO(
            kLog,
            "resource.image.loaded",
            "server",
            server,
            "language",
            language,
            "count",
            total_loaded
    );
}

bool BAASImageResource::is_loaded(
        const std::string& server,
        const std::string& language,
        const std::string& group,
        const std::string& name
) const
{
    return is_loaded(get_resource_pointer(server, language, group, name));
}

int BAASImageResource::load_from_json(
        const std::string& server,
        const std::string& language,
        const std::filesystem::path& json_path
)
{
    std::lock_guard<std::mutex> load_lock(load_mutex_);
    std::filesystem::path base_dir;
    resource_path(server, language, "", base_dir);
    const std::string scope_key = make_scope_key(server, language);
    std::map<std::string, BAASImage> staged_images;
    const int loaded = load_from_json_root(
            scope_key + ".",
            scope_key,
            base_dir,
            json_path,
            staged_images
    );
    if (!staged_images.empty()) {
        std::unique_lock<std::shared_mutex> lock(resource_mutex);
        for (auto& [key, img] : staged_images) {
            images_.insert_or_assign(key, std::move(img));
        }
    }
    return loaded;
}

int BAASImageResource::load_from_json_root(
        const std::string& key_prefix,
        const std::string& log_scope,
        const std::filesystem::path& base_dir,
        const std::filesystem::path& json_path,
        std::map<std::string, BAASImage>& staged_images
)
{
    int successfully_loaded_cnt = 0;
    BAASConfig info(json_path, false);
    const std::string group = info.getString("group");
    const std::string rel_path = info.getString("path");
    const std::string json_ptr = "/image";
    const nlohmann::json j = info.get(json_ptr, nlohmann::json());
    if (!j.is_object()) {
        return 0;
    }
    const std::filesystem::path group_path = base_dir / BAASTextUtil::utf8_to_path(rel_path);
    for (const auto& it : j.items()) {
        const std::string& name = it.key();
        const std::vector<int> region =
                info.get(json_ptr + "/" + name + "/region", std::vector<int>{-1, -1, -1, -1});
        const std::uint8_t dir = info.get(json_ptr + "/" + name + "/direction", std::uint8_t(0));
        BAASImage image(region, dir);
        const std::filesystem::path image_path = group_path / BAASTextUtil::utf8_to_path(name + ".png");
        const std::string full_key = key_prefix + group + "." + name;
        if (!BAASImageUtil::load(image_path, image.image)) {
            BAAS_LOG_ERROR(kLog, "resource.image.load_failed", "key", full_key, "path", image_path);
            continue;
        }
        if (!check_shape(image, log_scope, "", group, name)) {
            continue;
        }
        image.mean_rgb = BAASImageUtil::get_mean_rgb(image.image);
        BAASImageUtil::gen_not_black_region_mask(image.image, image.non_black_mask);
        image.non_black_mean_rgb = BAASImageUtil::get_region_not_black_mean_rgb(image.image);
        image.has_non_black_cache = true;
        ++successfully_loaded_cnt;
        staged_images.insert_or_assign(full_key, std::move(image));
    }
    return successfully_loaded_cnt;
}

void BAASImageResource::resource_path(
        const std::string& server,
        const std::string& language,
        const std::string& suffix,
        std::filesystem::path& out
)
{
    out = BAAS_IMAGE_RESOURCE_DIR /
          BAASTextUtil::utf8_to_path(server) /
          BAASTextUtil::utf8_to_path(language) /
          BAASTextUtil::utf8_to_path(suffix);
}

bool BAASImageResource::check_shape(
        const BAASImage& image,
        const std::string& server,
        const std::string& language,
        const std::string& group,
        const std::string& name
)
{
    if (image.region == BAASRectangle(-1, -1, -1, -1)) {
        return true;
    }
    const int h_record = image.region.lr.y - image.region.ul.y;
    const int w_record = image.region.lr.x - image.region.ul.x;
    const int h_true = image.image.rows;
    const int w_true = image.image.cols;
    if (h_record != h_true || w_record != w_true) {
        BAAS_LOG_ERROR(
                kLog,
                "resource.image.shape_mismatch",
                "key",
                resource_pointer(server, language, group, name),
                "recorded_h",
                h_record,
                "recorded_w",
                w_record,
                "actual_h",
                h_true,
                "actual_w",
                w_true
        );
        return false;
    }
    return true;
}

BAASImageResource::BAASImageResource() = default;

BAAS_NAMESPACE_END
