#include "cli/OcrConnection.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "BAASLocalHttp.h"
#include "BAAS_version.h"
#include "RuntimePaths.h"
#include "cli/RuntimeInstanceLock.h"
#include "ocr_server/RemoteOcrClient.h"

BAAS_NAMESPACE_BEGIN

std::unique_ptr<IOcrBackend> connect_ocr(const CliRequest& request)
{
    auto endpoint = request.value(request.command == CliCommand::FIGHT ? "--ocr-server" : "--server-url");
    const auto file = request.value("--runtime-file");
    if (endpoint.empty() && file.empty()) {
        return {};
    }
    auto token = ipc_token_from_environment();
    nlohmann::json record;
    if (!file.empty()) {
        const auto path = utf8_to_path(file);
        if (std::filesystem::is_symlink(path) || !std::filesystem::is_regular_file(path) ||
            std::filesystem::file_size(path) > 16384) {
            throw std::runtime_error("Invalid runtime file");
        }
        std::ifstream input(path);
        record = nlohmann::json::parse(input);
        if (record.at("role") != "ocr_serve" || record.at("commit") != GIT_HASH ||
            record.at("protocol_version") != 1 || !record.at("auth_required").get<bool>() ||
            (!endpoint.empty() && endpoint != record.at("url").get<std::string>())) {
            throw std::runtime_error("Runtime identity mismatch");
        }
        endpoint = record.at("url");
        if (token.empty()) {
            token = record.value("auth_token", "");
        }
    }
    if (token.empty()) {
        throw std::runtime_error("Missing remote OCR credential");
    }
    return std::make_unique<RemoteOcrClient>(endpoint, token, random_ipc_token(), record);
}

BAAS_NAMESPACE_END
