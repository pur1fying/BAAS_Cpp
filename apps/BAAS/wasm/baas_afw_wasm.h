#ifndef BAAS_CPP_WASM_BAAS_AFW_WASM_H_
#define BAAS_CPP_WASM_BAAS_AFW_WASM_H_

#include <cstdint>

extern "C" {

// Contract C: Executes a UTF-8 JSON authoring/validation RPC request and returns
// a heap-allocated UTF-8 JSON response buffer. Caller must release via baas_afw_free().
char* baas_afw_invoke(
        const char* req_utf8,
        std::uint32_t req_len,
        std::uint32_t* out_len
) noexcept;

void baas_afw_free(char* ptr) noexcept;

} // extern "C"

#endif // BAAS_CPP_WASM_BAAS_AFW_WASM_H_
