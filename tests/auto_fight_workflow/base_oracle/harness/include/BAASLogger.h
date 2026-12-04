#pragma once
#include <filesystem>
#include <string>
#include <vector>
#include "core_defines.h"
BAAS_NAMESPACE_BEGIN
class BAASLogger {
public:
    std::vector<std::string> errors;
    void BAASError(const std::string& message) { errors.push_back(message); }
    void BAASInfo(const std::string&) {}
    void sub_title(const std::string&) {}
    void hr(const std::string&) {}
    void Path(const std::filesystem::path&, int = 0) {}
};
extern BAASLogger* BAASGlobalLogger;
BAAS_NAMESPACE_END
