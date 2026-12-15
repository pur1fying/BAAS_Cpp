#ifndef BAAS_CPP_CONFIG_BAASGLOBALSETTING_H_
#define BAAS_CPP_CONFIG_BAASGLOBALSETTING_H_

#include <memory>

#include "config/BAASConfig.h"

BAAS_NAMESPACE_BEGIN

class BAASGlobalSetting : public BAASConfig {
    struct Key {};

public:
    explicit BAASGlobalSetting(Key);
    static void reset() noexcept;

    static BAASGlobalSetting* getGlobalSetting();

    static void check_global_setting_exist();

    void update_global_setting();

    void update_global_setting(const BAASConfig& reference_setting);

    [[nodiscard]] inline int ocr_gpu_id() const noexcept
    {
        return getInt("/ocr/gpu_id", -1);
    }

    [[nodiscard]] inline int ocr_num_thread() const noexcept
    {
        return getInt("/ocr/num_thread", 4);
    }

    [[nodiscard]] inline bool ocr_enable_cpu_memory_arena() const noexcept
    {
        return getBool("/ocr/enable_cpu_memory_arena", false);
    }

private:
    static std::unique_ptr<BAASGlobalSetting> globalSetting;
};

extern BAASGlobalSetting* global_setting;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CONFIG_BAASGLOBALSETTING_H_
