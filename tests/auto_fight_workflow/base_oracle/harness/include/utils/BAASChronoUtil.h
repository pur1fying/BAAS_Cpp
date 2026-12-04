#pragma once
class BAASChronoUtil {
public:
    static long long getCurrentTimeMS() { return ++now_; }
private:
    inline static long long now_ = 0;
};
