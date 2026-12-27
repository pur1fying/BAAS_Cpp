#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_BATTLESESSIONCONTEXT_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_BATTLESESSIONCONTEXT_H_

#include <memory>
#include <string>

#include "ScreenshotFrame.h"
#include "config/BAASUserConfig.h"
#include "core_defines.h"
#include "feature/FeatureContext.h"
#include "ocr_server/IOcrBackend.h"
#include "procedure/ProcedureContext.h"

BAAS_NAMESPACE_BEGIN

// Narrow runtime session contract consumed by AutoFight without coupling to BAAS.h.
class BattleSessionContext {
public:
    virtual ~BattleSessionContext() = default;

    virtual void ensure_running() = 0;

    [[nodiscard]] virtual int max_updater_threads() const noexcept
    {
        return 2;
    }

    [[nodiscard]] virtual bool has_live_device() const noexcept
    {
        return false;
    }

    [[nodiscard]] virtual const BAASUserConfig* user_config() const noexcept
    {
        return nullptr;
    }

    [[nodiscard]] virtual std::string server() const
    {
        return {};
    }

    [[nodiscard]] virtual std::string language() const
    {
        return {};
    }

    [[nodiscard]] virtual std::string image_resource_prefix() const
    {
        return {};
    }

    [[nodiscard]] virtual std::shared_ptr<IOcrBackend> ocr_backend()
    {
        return nullptr;
    }

    [[nodiscard]] virtual FeatureContext make_feature_context(bool show_log = false) const
    {
        FeatureContext ctx;
        ctx.frame = latest_frame();
        ctx.image_resource_prefix = image_resource_prefix();
        const std::string srv = server();
        ctx.rgb_feature_key = srv.empty() ? std::string("default") : (srv + "_" + language());
        ctx.show_log = show_log;
        return ctx;
    }

    virtual void capture_screenshot_and_reset_features()
    {
    }

    [[nodiscard]] virtual ScreenshotFrame latest_frame() const
    {
        return {};
    }

    [[nodiscard]] virtual bool at_fight_page()
    {
        return true;
    }

    virtual bool next_fight_frame(ScreenshotFrame& out_frame)
    {
        (void)out_frame;
        return false;
    }

    virtual void solve_procedure(
            const std::string& name,
            bool skip_first_screenshot = true
    )
    {
        (void)name;
        (void)skip_first_screenshot;
    }

    virtual void solve_procedure(
            const std::string& name,
            ProcedureResult& out,
            bool skip_first_screenshot = true
    )
    {
        (void)name;
        (void)out;
        (void)skip_first_screenshot;
    }

    virtual void solve_procedure(
            const std::string& name,
            const ProcedurePatch& patch,
            bool skip_first_screenshot = true
    )
    {
        (void)name;
        (void)patch;
        (void)skip_first_screenshot;
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_BATTLESESSIONCONTEXT_H_
