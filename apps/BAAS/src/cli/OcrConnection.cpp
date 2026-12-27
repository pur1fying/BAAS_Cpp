#include "cli/OcrConnection.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "BAASLocalHttp.h"
#include "BAAS_version.h"
#include "host/BAASRuntimeInstanceLock.h"
#include "ocr_server/RemoteOcrClient.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

std::unique_ptr<IOcrBackend> connect_ocr(
        const std::string& endpoint_arg,
        const std::string& runtime_file
)
{
    std::string endpoint = endpoint_arg;
    if (endpoint.empty() && runtime_file.empty()) {
        return {};
    }
    auto token = ipc_token_from_environment();
    nlohmann::json record;
    if (!runtime_file.empty()) {
        const auto path = BAASTextUtil::utf8_to_path(runtime_file);
        if (std::filesystem::is_symlink(path) || !std::filesystem::is_regular_file(path) ||
            std::filesystem::file_size(path) > 16384) {
            throw std::runtime_error("Invalid runtime file");
        }
        try {
            std::ifstream input(path);
            record = nlohmann::json::parse(input);
            if (!record.is_object() ||
                !record.contains("role") || !record.contains("commit") ||
                !record.contains("protocol_version") || !record.contains("auth_required") ||
                !record.contains("url") ||
                !record.at("auth_required").is_boolean() || !record.at("url").is_string()) {
                throw std::runtime_error("Invalid runtime file");
            }
            if (record.at("role") != "ocr_serve" || record.at("commit") != GIT_HASH ||
                record.at("protocol_version") != 1 || !record.at("auth_required").get<bool>() ||
                (!endpoint.empty() && endpoint != record.at("url").get<std::string>())) {
                throw std::runtime_error("Runtime identity mismatch");
            }
            endpoint = record.at("url").get<std::string>();
            if (token.empty() && record.contains("auth_token") && record.at("auth_token").is_string()) {
                token = record.at("auth_token").get<std::string>();
            }
        } catch (const nlohmann::json::exception&) {
            throw std::runtime_error("Invalid runtime file");
        }
    }
    if (token.empty()) {
        throw std::runtime_error("Missing remote OCR credential");
    }
    return std::make_unique<RemoteOcrClient>(endpoint, token, baas_random_ipc_token(), record);
}

BAAS_NAMESPACE_END
