#include "BAASLocalHttp.h"

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <system_error>

BAAS_NAMESPACE_BEGIN

static std::string ipc_credential;

std::string consume_ipc_environment()
{
    ipc_credential.clear();
#ifdef _WIN32
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, "BAAS_IPC_TOKEN") != 0 || raw == nullptr) {
        return {};
    }
    ipc_credential.assign(raw);
    std::free(raw);
    const auto error = _putenv_s("BAAS_IPC_TOKEN", "");
#else
    const auto value = std::getenv("BAAS_IPC_TOKEN");
    if (value == nullptr) {
        return {};
    }
    ipc_credential = value;
    const auto error = unsetenv("BAAS_IPC_TOKEN");
#endif
    if (error != 0) {
        throw std::runtime_error("Cannot clear inherited credential");
    }
    return ipc_credential;
}

const std::string& raw_ipc_token_from_environment() noexcept
{
    return ipc_credential;
}

std::string ipc_token_from_environment()
{
    const auto& token = ipc_credential;
    if (token.empty()) {
        return {};
    }
    if (token.size() != 64 || token.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
        throw std::invalid_argument("Invalid IPC credential");
    }
    return token;
}

bool local_http_request(const httplib::Request& request, int port)
{
    if (request.remote_addr != "127.0.0.1" && request.remote_addr != "::1" &&
        request.remote_addr != "::ffff:127.0.0.1") {
        return false;
    }
    if (request.get_header_value_count("Host") != 1 || request.get_header_value_count("Origin") > 1) {
        return false;
    }
    const auto host = request.get_header_value("Host");
    bool valid = false;
    for (const std::string name : {"localhost", "127.0.0.1", "[::1]"}) {
        if (host == name || host == name + ":" + std::to_string(port)) {
            valid = true;
        }
    }
    if (!valid) {
        return false;
    }
    const auto origin = request.get_header_value("Origin");
    if (origin.empty() || origin == "tauri://localhost" || origin == "https://tauri.localhost") {
        return true;
    }
    for (const std::string prefix : {"http://localhost", "https://localhost", "http://127.0.0.1",
                                     "https://127.0.0.1", "http://[::1]", "https://[::1]"}) {
        if (origin == prefix) {
            return true;
        }
        if (origin.starts_with(prefix + ":")) {
            int value = 0;
            const auto end = origin.data() + origin.size();
            const auto parsed = std::from_chars(origin.data() + prefix.size() + 1, end, value);
            return parsed.ec == std::errc{} && parsed.ptr == end && value > 0 && value <= 65535;
        }
    }
    return false;
}

bool authenticated_request(const httplib::Request& request, const std::string& token)
{
    if (token.empty()) {
        return true;
    }
    if (request.get_header_value_count("Authorization") + request.get_header_value_count("X-BAAS-Token") != 1) {
        return false;
    }
    auto candidate = request.get_header_value("X-BAAS-Token");
    if (request.has_header("Authorization")) {
        candidate = request.get_header_value("Authorization");
        if (!candidate.starts_with("Bearer ")) {
            return false;
        }
        candidate.erase(0, 7);
    }
    if (candidate.size() != token.size()) {
        return false;
    }
    volatile unsigned int difference = 0;
    for (std::size_t i = 0; i < token.size(); ++i) {
        difference = difference | static_cast<unsigned int>(candidate[i] ^ token[i]);
    }
    return difference == 0;
}

BAAS_NAMESPACE_END
