#ifndef BAAS_CPP_BAASLOCALHTTP_H_
#define BAAS_CPP_BAASLOCALHTTP_H_

#include <string>

#include <httplib.h>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

std::string consume_ipc_environment();
[[nodiscard]] const std::string& raw_ipc_token_from_environment() noexcept;
std::string ipc_token_from_environment();
bool local_http_request(const httplib::Request& request, int port);
bool authenticated_request(const httplib::Request& request, const std::string& token);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAASLOCALHTTP_H_
