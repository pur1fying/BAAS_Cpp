#ifndef BAAS_CPP_BAASIMAGERESOURCE_H_
#define BAAS_CPP_BAASIMAGERESOURCE_H_

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include <opencv2/opencv.hpp>

#include "BAASExceptions.h"
#include "BAASTypes.h"

BAAS_NAMESPACE_BEGIN

struct BAASImage {
    BAASRectangle region;
    std::uint8_t direction = 0;
    cv::Mat image;
    cv::Vec3b mean_rgb;
    cv::Mat non_black_mask;
    cv::Vec3b non_black_mean_rgb{0, 0, 0};
    bool has_non_black_cache = false;

    explicit BAASImage(
            int ulx,
            int uly,
            int lrx,
            int lry,
            std::uint8_t dir
    );

    explicit BAASImage(
            const std::vector<int>& rg,
            std::uint8_t dir
    );

    BAASImage() = default;

    [[nodiscard]] bool empty() const;

    [[nodiscard]] std::string get_size() const;

    [[nodiscard]] std::string get_mean_rgb() const;

    static constexpr auto _vec3_format = "({:>3},{:>3},{:>3})";
};

class BAASImageResource {
public:
    static BAASImageResource* get_instance();

    void get(
            const std::string& resource_pointer,
            cv::Mat& out
    ) const;

    void get(
            const std::string& resource_pointer,
            BAASImage& out
    ) const;

    void set(
            const std::string& server,
            const std::string& language,
            const std::string& group,
            const std::string& name,
            const BAASImage& res
    );

    static inline std::string get_resource_pointer(
            const std::string& server,
            const std::string& language,
            const std::string& group,
            const std::string& name
    )
    {
        return server + "." + language + "." + group + "." + name;
    }

    bool remove(const std::string& key);

    void clear();

    void show() const;

    [[nodiscard]] bool is_loaded(
            const std::string& server,
            const std::string& language,
            const std::string& group,
            const std::string& name
    ) const;

    [[nodiscard]] bool is_loaded(const std::string& key) const;

    [[nodiscard]] bool is_scope_loaded(const std::string& scope) const;

    [[nodiscard]] bool is_scope_loaded(
            const std::string& server,
            const std::string& language
    ) const;

    void keys(std::vector<std::string>& out) const;

    [[nodiscard]] bool resolve_key(
            const std::string& prefix,
            const std::string& group_and_name,
            std::string& out_key
    ) const;

    [[nodiscard]] inline bool resolve_key(
            const std::string& prefix,
            const std::string& group,
            const std::string& name,
            std::string& out_key
    ) const
    {
        return resolve_key(prefix, group + "." + name, out_key);
    }

    void load_shared();

    void load(
            const std::string& server,
            const std::string& language
    );

    int load_from_json(
            const std::string& server,
            const std::string& language,
            const std::filesystem::path& json_path
    );

    static inline std::string resource_pointer(
            const std::string& server,
            const std::string& language,
            const std::string& group,
            const std::string& name
    )
    {
        return server + "." + language + "." + group + "." + name;
    }

    static inline std::string resource_pointer(
            const std::string& prefix,
            const std::string& group,
            const std::string& name
    )
    {
        return prefix + group + "." + name;
    }

    static void resource_path(
            const std::string& server,
            const std::string& language,
            const std::string& suffix,
            std::filesystem::path& out
    );

    static bool check_shape(
            const BAASImage& image,
            const std::string& server,
            const std::string& language,
            const std::string& group,
            const std::string& name
    );

private:
    void load_shared_locked();

    static int load_from_json_root(
            const std::string& key_prefix,
            const std::string& log_scope,
            const std::filesystem::path& base_dir,
            const std::filesystem::path& json_path,
            std::map<std::string, BAASImage>& staged_images
    );

    BAASImageResource();

    std::map<std::string, BAASImage> images_;
    std::unordered_set<std::string> loaded_scopes_;

    // Lock order invariant: always acquire load_mutex_ before resource_mutex.
    mutable std::mutex load_mutex_;
    mutable std::shared_mutex resource_mutex;
};

class GetResourceError : public BAASException {
public:
    explicit GetResourceError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

extern BAASImageResource* resource;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAASIMAGERESOURCE_H_
