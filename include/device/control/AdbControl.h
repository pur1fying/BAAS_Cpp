#ifndef BAAS_CPP_DEVICE_CONTROL_ADBCONTROL_H_
#define BAAS_CPP_DEVICE_CONTROL_ADBCONTROL_H_

#include "device/control/BaseControl.h"

BAAS_NAMESPACE_BEGIN

class AdbControl : public BaseControl {
public:
    explicit AdbControl(BAASConnection* connection);

    ~AdbControl() override = default;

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
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_CONTROL_ADBCONTROL_H_
