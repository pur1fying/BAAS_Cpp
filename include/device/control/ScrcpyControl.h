#ifndef BAAS_CPP_DEVICE_CONTROL_SCRCPYCONTROL_H_
#define BAAS_CPP_DEVICE_CONTROL_SCRCPYCONTROL_H_

#include <memory>

#include "device/BAASScrcpyClient.h"
#include "device/control/BaseControl.h"

BAAS_NAMESPACE_BEGIN

class ScrcpyControl : public BaseControl {
public:
    explicit ScrcpyControl(BAASConnection* connection);

    ~ScrcpyControl() override = default;

    void init() override;

    void click(
            int x,
            int y
    ) override;

    void long_click(
            int x,
            int y,
            double duration
    ) override;

    void swipe(
            int x1,
            int y1,
            int x2,
            int y2,
            double duration
    ) override;

    void exit() override;

private:
    std::shared_ptr<BAASScrcpyClient> client;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_CONTROL_SCRCPYCONTROL_H_
