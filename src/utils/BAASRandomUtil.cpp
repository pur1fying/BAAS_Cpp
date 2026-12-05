#include "utils/BAASRandomUtil.h"

#include <algorithm>
#include <cstdio>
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

std::istream& BAASRandomUtil::safeGetLine(
        std::istream& is,
        std::string& t
)
{
    t.clear();

    std::istream::sentry se(is, true);
    std::streambuf* sb = is.rdbuf();

    if (se) {
        for (;;) {
            int c = sb->sbumpc();
            switch (c) {
                case '\n':
                    return is;
                case '\r':
                    if (sb->sgetc() == '\n') {
                        sb->sbumpc();
                    }
                    return is;
                case EOF:
                    if (t.empty()) {
                        is.setstate(std::ios::eofbit);
                    }
                    return is;
                default:
                    t += static_cast<char>(c);
            }
        }
    }

    return is;
}

BAAS_NAMESPACE_END
