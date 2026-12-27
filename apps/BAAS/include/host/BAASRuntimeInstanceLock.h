#ifndef BAAS_CPP_HOST_BAASRUNTIMEINSTANCELOCK_H_
#define BAAS_CPP_HOST_BAASRUNTIMEINSTANCELOCK_H_

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASRuntimeLockOptions {
    std::string expected_role;
    std::string expected_event = "ready";
    std::size_t max_existing_file_bytes = 16384;
};

// Cross-process exclusive runtime lock & atomic metadata publisher.
// Parameterized by expected_role (reusable across ocr_serve, mcp, fight, and custom roles),
// tolerates 0-byte leftover files from prior crashes, and enforces owner-only ACLs / O_NOFOLLOW.
class BAASRuntimeInstanceLock {
public:
    explicit BAASRuntimeInstanceLock(
            const std::filesystem::path& file,
            BAASRuntimeLockOptions options = {}
    );

    ~BAASRuntimeInstanceLock() noexcept;

    BAASRuntimeInstanceLock(const BAASRuntimeInstanceLock&) = delete;
    BAASRuntimeInstanceLock& operator=(const BAASRuntimeInstanceLock&) = delete;
    BAASRuntimeInstanceLock(BAASRuntimeInstanceLock&& other) noexcept;
    BAASRuntimeInstanceLock& operator=(BAASRuntimeInstanceLock&& other) noexcept;

    void publish(const std::string& data);

    void publish_json(const nlohmann::json& record);

    void release() noexcept;

    [[nodiscard]] bool is_locked() const noexcept;

    [[nodiscard]] const std::filesystem::path& runtime_file() const noexcept
    {
        return file_;
    }

    [[nodiscard]] const std::filesystem::path& lock_file() const noexcept
    {
        return lock_file_;
    }

    [[nodiscard]] const std::string& expected_role() const noexcept
    {
        return options_.expected_role;
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::filesystem::path file_;
    std::filesystem::path lock_file_;
    BAASRuntimeLockOptions options_;
    std::string published_;
};

[[nodiscard]] std::string baas_random_ipc_token();

[[nodiscard]] std::filesystem::path baas_private_runtime_root();

// Computes a private runtime lock file path keyed by SHA-256 of canonical scope_path.
[[nodiscard]] std::filesystem::path baas_runtime_lock_path(
        const std::filesystem::path& scope_path,
        const std::string& role,
        const std::filesystem::path& runtime_root = {}
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASRUNTIMEINSTANCELOCK_H_
