#ifndef BAAS_CPP_CLI_RUNTIMEINSTANCELOCK_H_
#define BAAS_CPP_CLI_RUNTIMEINSTANCELOCK_H_

#include <filesystem>
#include <memory>
#include <string>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class RuntimeInstanceLock {
public:
    explicit RuntimeInstanceLock(const std::filesystem::path& file);
    ~RuntimeInstanceLock();

    void publish(const std::string& data);

private:
    struct Handle;
    std::unique_ptr<Handle> handle_;
    std::filesystem::path file_;
    std::string published_;
};

std::string random_ipc_token();
std::filesystem::path private_runtime_root();

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_RUNTIMEINSTANCELOCK_H_
