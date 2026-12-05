#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_AUTHORINGHASH_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_AUTHORINGHASH_H_

#include <string>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

// Portable pure-C++20 SHA-256 digest shared identically by Native and WASM builds.
std::string sha256_hex(const std::string& input);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_AUTHORINGHASH_H_
