#ifndef BAAS_CPP_OCR_SHAREDMODELCACHE_H_
#define BAAS_CPP_OCR_SHAREDMODELCACHE_H_

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

[[nodiscard]] inline std::string make_ort_model_cache_key(
        const std::string& model_identity,
        int gpu_id,
        int num_thread,
        bool enable_cpu_memory_arena
)
{
    return model_identity +
           "|gpu=" + std::to_string(gpu_id) +
           "|threads=" + std::to_string(num_thread) +
           "|arena=" + (enable_cpu_memory_arena ? "1" : "0");
}

template <typename Net>
class SharedModelCache {
public:
    SharedModelCache() = default;
    ~SharedModelCache() = default;

    SharedModelCache(const SharedModelCache&) = delete;
    SharedModelCache& operator=(const SharedModelCache&) = delete;

    template <typename Factory>
    std::pair<std::shared_ptr<Net>, bool> get_or_create(
            const std::string& key,
            Factory&& factory
    )
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            if (auto existing = it->second.lock()) {
                return {std::move(existing), false};
            }
            entries_.erase(it);
        }
        std::shared_ptr<Net> instance = std::forward<Factory>(factory)();
        entries_[key] = instance;
        return {std::move(instance), true};
    }

    bool try_release(const std::string& key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        if (it == entries_.end()) {
            return false;
        }
        if (!it->second.expired()) {
            return false;
        }
        entries_.erase(it);
        return true;
    }

    std::size_t try_release_all()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (!it->second.expired()) {
                ++it;
                continue;
            }
            it = entries_.erase(it);
        }
        return entries_.size();
    }

    void erase(const std::string& key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.erase(key);
    }

    [[nodiscard]] bool contains(const std::string& key) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        return it != entries_.end() && !it->second.expired();
    }

    [[nodiscard]] std::size_t size() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::weak_ptr<Net>> entries_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SHAREDMODELCACHE_H_
