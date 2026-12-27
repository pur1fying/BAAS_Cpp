#include "utils/BAASRandomUtil.h"

#include <algorithm>
#include <random>

BAAS_NAMESPACE_BEGIN

namespace {

std::mt19937& thread_local_rng()
{
    thread_local std::mt19937 rng(std::random_device{}());
    return rng;
}

} // namespace

double BAASRandomUtil::genRandDouble(
        const double& min,
        const double& max
)
{
    double lo = min;
    double hi = max;
    if (lo > hi) {
        std::swap(lo, hi);
    }
    if (lo == hi) {
        return lo;
    }
    std::uniform_real_distribution<double> dis(lo, hi);
    return dis(thread_local_rng());
}

int BAASRandomUtil::genRandInt(
        const int& min,
        const int& max
)
{
    int lo = min;
    int hi = max;
    if (lo > hi) {
        std::swap(lo, hi);
    }
    std::uniform_int_distribution<int> dis(lo, hi);
    return dis(thread_local_rng());
}

BAAS_NAMESPACE_END
