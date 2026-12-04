#include "device/screenshot/LDOpenGLScreenshot.h"

#ifdef _WIN32

BAAS_NAMESPACE_BEGIN

LDOpenGLScreenshot::LDOpenGLScreenshot(BAASConnection* connection)
    : BaseScreenshot(connection)
{
}

void LDOpenGLScreenshot::init()
{
    ldopengl_connection = BAASLdopengl::get_instance(connection);
    instance_id = ldopengl_connection->get_instance_id();
}

void LDOpenGLScreenshot::screenshot(cv::Mat& output)
{
    ldopengl_connection->screenshot(output);
}

void LDOpenGLScreenshot::exit()
{
    ldopengl_connection.reset();
    if (instance_id >= 0) {
        BAASLdopengl::release(instance_id);
        instance_id = -1;
    }
}

bool LDOpenGLScreenshot::is_lossy()
{
    return false;
}

BAAS_NAMESPACE_END

#endif // _WIN32
