#include "baas_afw_wasm.h"

#include <cstdlib>
#include <cstring>
#include <string>

#include "module/auto_fight/authoring/AuthoringService.h"

#ifndef BAAS_GIT_COMMIT
#define BAAS_GIT_COMMIT "unknown"
#endif

namespace {

char* allocate_response_buffer(const std::string& payload, std::uint32_t* out_len) noexcept
{
    const std::size_t n = payload.size();
    char* buf = static_cast<char*>(std::malloc(n + 1));
    if (buf == nullptr) {
        if (out_len != nullptr) {
            *out_len = 0;
        }
        return nullptr;
    }
    if (n > 0) {
        std::memcpy(buf, payload.data(), n);
    }
    buf[n] = '\0';
    if (out_len != nullptr) {
        *out_len = static_cast<std::uint32_t>(n);
    }
    return buf;
}

} // namespace

extern "C" {

char* baas_afw_invoke(
        const char* req_utf8,
        std::uint32_t req_len,
        std::uint32_t* out_len
) noexcept
{
    try {
        if (req_utf8 == nullptr && req_len > 0) {
            static const std::string kNullErr =
                    "{\"ok\":false,\"error\":{\"code\":\"NULL_REQUEST_POINTER\",\"message\":\"req_utf8 is null.\"}}";
            return allocate_response_buffer(kNullErr, out_len);
        }
        const std::string request = (req_utf8 == nullptr || req_len == 0)
                ? std::string{}
                : std::string(req_utf8, static_cast<std::size_t>(req_len));
        const std::string response = baas::dispatch_authoring_json_request(
                request,
                std::string(BAAS_GIT_COMMIT)
        );
        return allocate_response_buffer(response, out_len);
    } catch (...) {
        static const std::string kBoundaryErr =
                "{\"ok\":false,\"error\":{\"code\":\"C_ABI_BOUNDARY_FAILURE\",\"message\":\"Unhandled C ABI exception.\"}}";
        return allocate_response_buffer(kBoundaryErr, out_len);
    }
}

void baas_afw_free(char* ptr) noexcept
{
    std::free(ptr);
}

} // extern "C"
