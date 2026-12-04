#include "BAASTypes.h"

#include <cmath>
#include <numbers>

BAAS_NAMESPACE_BEGIN

BAASPoint::BAASPoint()
    : x(0),
      y(0)
{
}

BAASPoint::BAASPoint(
        int xx,
        int yy
)
    : x(xx),
      y(yy)
{
}

BAASPoint BAASPoint::rotate(
        int r,
        int angle
) const
{
    double radian = angle * std::numbers::pi / 180.0;
    return {
        static_cast<int>(x - r * std::sin(radian)),
        static_cast<int>(y - r * std::cos(radian))
    };
}

BAASRectangle::BAASRectangle()
    : ul(0, 0),
      lr(0, 0)
{
}

BAASRectangle::BAASRectangle(
        int x1,
        int y1,
        int x2,
        int y2
)
    : ul(x1, y1),
      lr(x2, y2)
{
}

BAASRectangle::BAASRectangle(
        BAASPoint p1,
        BAASPoint p2
)
    : ul(p1),
      lr(p2)
{
}

BAAS_NAMESPACE_END
