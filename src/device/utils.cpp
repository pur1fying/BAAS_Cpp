#include "device/utils.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>

BAAS_NAMESPACE_BEGIN

void calc_swipe_params(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration,
        int& step_len,
        double& sleep_delay
)
{
    const int dis_squared = squared_distance(x1, y1, x2, y2);
    sleep_delay = 0.005;
    if (dis_squared <= 25) {
        step_len = 5;
        return;
    }

    int total_steps = (std::max)(1, static_cast<int>(duration * 1000.0) / 5);
    const int dis = static_cast<int>(std::sqrt(static_cast<double>(dis_squared)));
    step_len = (dis / total_steps) + 1;
    if (step_len < 5) {
        step_len = 5;
        total_steps = (std::max)(1, dis / 5);
        sleep_delay = duration / static_cast<double>(total_steps);
    }
}

void insert_swipe(
        std::vector<std::pair<int, int>>& output,
        int start_x,
        int start_y,
        int end_x,
        int end_y,
        int step_len
)
{
    step_len = (std::max)(1, step_len);

    output.clear();
    output.emplace_back(start_x, start_y);
    const int dis = squared_distance(start_x, start_y, end_x, end_y);
    if (dis < step_len * step_len) {
        output.emplace_back(end_x, end_y);
        return;
    }

    const double total_len = std::sqrt(static_cast<double>(dis));
    const int step_num = static_cast<int>(std::ceil(total_len / static_cast<double>(step_len)));
    const double dx = static_cast<double>(end_x - start_x) / static_cast<double>(step_num);
    const double dy = static_cast<double>(end_y - start_y) / static_cast<double>(step_num);
    for (int i = 1; i < step_num; ++i) {
        output.emplace_back(
                start_x + static_cast<int>(std::round(static_cast<double>(i) * dx)),
                start_y + static_cast<int>(std::round(static_cast<double>(i) * dy))
        );
    }

    output.emplace_back(end_x, end_y);
}

int MuMu_serial2instance_id(const std::string& serial)
{
    const int port = serial2port(serial);
    if (port >= 16384 && port < 16384 + 32 * 32) {
        const int shifted = port - 16384 + 16;
        const int index = shifted / 32;
        const int offset = (shifted % 32) - 16;
        if (index >= 0 && index <= 31 && offset >= -2 && offset <= 2) {
            return index;
        }
        return -1;
    }
    if (port >= 5555 && port < 5555 + 64) {
        const int temp = port - 5555;
        const int index = temp / 2;
        if (index <= 31) {
            return index;
        }
    }
    return -1;
}

bool serialHost(
        const std::string& serial,
        std::string& host
)
{
    const std::size_t pos = serial.find(':');
    if (pos == std::string::npos) {
        host.clear();
        return false;
    }
    host = serial.substr(0, pos);
    return true;
}

bool serialPort(
        const std::string& serial,
        std::string& port
)
{
    const std::size_t pos = serial.find(':');
    if (pos == std::string::npos) {
        port.clear();
        return false;
    }
    port = serial.substr(pos + 1);
    return true;
}

int serial2port(const std::string& serial)
{
    int res = 0;
    if (serial.starts_with("127.0.0.1:")) {
        try {
            res = std::stoi(serial.substr(10));
        } catch (const std::exception&) {
        }
    } else if (serial.starts_with("emulator-")) {
        try {
            res = std::stoi(serial.substr(9));
        } catch (const std::exception&) {
        }
    }
    return res;
}

bool isMuMuFamily(const std::string& serial)
{
    return serial == "127.0.0.1:7555" || isMuMu12Family(serial);
}

bool isMuMu12Family(const std::string& serial)
{
    const int port = serial2port(serial);
    return port >= 16384 && port <= 17408;
}

std::pair<std::string, std::string> serialToHostPort(const std::string& serial)
{
    const std::size_t pos = serial.find(':');
    if (pos == std::string::npos) {
        return {"", ""};
    }
    return {serial.substr(0, pos), serial.substr(pos + 1)};
}

BAAS_NAMESPACE_END
