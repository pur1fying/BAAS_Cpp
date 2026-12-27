#include "BAASImageResource.h"

#include <mutex>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "config/BAASConfig.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("resource.image");

} // namespace

BAASImageResource* BAASImageResource::instance = nullptr;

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
    static std::mutex init_mutex;
    std::lock_guard<std::mutex> lock(init_mutex);
    if (instance == nullptr) {
        instance = new BAASImageResource();
    }
    return instance;
}

void BAASImageResource::get(
        const std::string& resource_pointer,
        cv::Mat& out
) const
{
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    auto it = images.find(resource_pointer);
    if (it == images.end()) {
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
    auto it = images.find(resource_pointer);
    if (it == images.end()) {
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
    images[get_resource_pointer(server, language, group, name)] = std::move(prepared);
}

bool BAASImageResource::remove(const std::string& key)
{
    std::unique_lock<std::shared_mutex> lock(resource_mutex);
    auto it = images.find(key);
    if (it == images.end()) {
        return false;
    }
    images.erase(it);
    return true;
}

void BAASImageResource::clear()
{
    std::unique_lock<std::shared_mutex> lock(resource_mutex);
    images.clear();
}

void BAASImageResource::show() const
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    BAAS_LOG_DEBUG(kLog, "resource.image.list_start", "count", images.size());
    for (const auto& [key, item] : images) {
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
    return images.find(key) != images.end();
}

void BAASImageResource::keys(std::vector<std::string>& out) const
{
    std::shared_lock<std::shared_mutex> lock(resource_mutex);
    out.clear();
    out.reserve(images.size());
    for (const auto& [key, _] : images) {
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
    if (images.find(primary) != images.end()) {
        out_key = primary;
        return true;
    }
    if (images.find(fallback) != images.end()) {
        out_key = fallback;
        return true;
    }
    out_key = primary;
    return false;
}

void BAASImageResource::load_shared()
{
    const std::string shared_checker = "shared..";
    {
        std::unique_lock<std::shared_mutex> lock(resource_mutex);
        if (images.find(shared_checker) != images.end()) {
            return;
        }
        images.emplace(shared_checker, BAASImage());
    }

    const std::filesystem::path shared_base = BAAS_IMAGE_RESOURCE_DIR / "shared";
    const std::filesystem::path info_path = shared_base / "image_info";
    if (!std::filesystem::exists(info_path)) {
        return;
    }

    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(info_path)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json_root("shared.", "shared", shared_base, entry.path());
        }
    }

    BAAS_LOG_INFO(kLog, "resource.image.shared_loaded", "count", total_loaded);
}

void BAASImageResource::load(
        const std::string& server,
        const std::string& language
)
{
    load_shared();
    BAAS_LOG_INFO(kLog, "resource.image.load_start", "server", server, "language", language);
    const std::string resource_load_checker = resource_pointer(server, language, "", "");
    {
        std::unique_lock<std::shared_mutex> lock(resource_mutex);
        if (images.find(resource_load_checker) != images.end()) {
            BAAS_LOG_DEBUG(kLog, "resource.image.already_loaded", "server", server, "language", language);
            return;
        }
        images.emplace(resource_load_checker, BAASImage());
    }

    std::filesystem::path info_path;
    resource_path(server, language, "image_info", info_path);
    if (!std::filesystem::exists(info_path)) {
        BAAS_LOG_INFO(kLog, "resource.image.using_shared_only", "server", server, "language", language);
        return;
    }

    int total_loaded = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(info_path)) {
        if (std::filesystem::is_regular_file(entry) && entry.path().extension() == ".json") {
            total_loaded += load_from_json(server, language, entry.path());
        }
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
    std::filesystem::path base_dir;
    resource_path(server, language, "", base_dir);
    return load_from_json_root(
            server + "." + language + ".",
            server + "." + language,
            base_dir,
            json_path
    );
}

int BAASImageResource::load_from_json_root(
        const std::string& key_prefix,
        const std::string& log_scope,
        const std::filesystem::path& base_dir,
        const std::filesystem::path& json_path
)
{
    int successfully_loaded_cnt = 0;
    BAASConfig info(json_path, false);
    std::string group = info.getString("group");
    std::string rel_path = info.getString("path");
    std::string json_ptr = "/image";
    nlohmann::json j = info.get(json_ptr, nlohmann::json());
    const std::filesystem::path group_path = base_dir / rel_path;
    for (const auto& it : j.items()) {
        const std::string& name = it.key();
        std::vector<int> region =
                info.get(json_ptr + "/" + name + "/region", std::vector<int>{-1, -1, -1, -1});
        std::uint8_t dir = info.get(json_ptr + "/" + name + "/direction", std::uint8_t(0));
        BAASImage image(region, dir);
        std::filesystem::path image_path = group_path / (name + ".png");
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
        {
            std::unique_lock<std::shared_mutex> lock(resource_mutex);
            images[full_key] = image;
        }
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
    out = BAAS_IMAGE_RESOURCE_DIR / server / language / suffix;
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
