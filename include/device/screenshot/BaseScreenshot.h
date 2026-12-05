#ifndef BAAS_CPP_DEVICE_SCREENSHOT_BASESCREENSHOT_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_BASESCREENSHOT_H_

#include <mutex>

#include <opencv2/opencv.hpp>

#include "device/BAASConnection.h"

BAAS_NAMESPACE_BEGIN

class BaseScreenshot {
public:
    explicit BaseScreenshot(BAASConnection* connection);

    virtual ~BaseScreenshot() = default;

    virtual void init();

    virtual void screenshot(cv::Mat& img);

    virtual void exit();

    virtual bool is_lossy();

protected:
    BAASConnection* connection = nullptr;
    cv::Mat image;
    std::mutex screenshot_mtx;
    BAASLogger* logger = nullptr;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_SCREENSHOT_BASESCREENSHOT_H_
