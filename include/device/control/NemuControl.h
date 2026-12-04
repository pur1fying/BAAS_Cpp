#ifndef BAAS_CPP_DEVICE_CONTROL_NEMUCONTROL_H_
#define BAAS_CPP_DEVICE_CONTROL_NEMUCONTROL_H_

#ifdef _WIN32

#include <memory>

#include "device/BAASNemu.h"
#include "device/control/BaseControl.h"

BAAS_NAMESPACE_BEGIN

class NemuControl : public BaseControl {
public:
    explicit NemuControl(BAASConnection* connection);

    ~NemuControl() override = default;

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
    std::shared_ptr<BAASNemu> nemu_connection;
};

BAAS_NAMESPACE_END

#endif // _WIN32

#endif // BAAS_CPP_DEVICE_CONTROL_NEMUCONTROL_H_
