#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_ATOMICFILE_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_ATOMICFILE_H_

#include <cstddef>
#include <filesystem>
#include <string>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

constexpr std::size_t MAX_WORKFLOW_FILE_BYTES = 8u * 1024u * 1024u;

struct AtomicReadOutcome {
    bool ok = false;
    bool exists = false;
    std::string bytes;
    std::string sha256;
    std::string error_code;
    std::string message;
};

struct AtomicWriteOutcome {
    bool ok = false;
    std::string sha256;
    std::string error_code;
    std::string message;
};

AtomicReadOutcome atomic_read_regular_file(
        const std::filesystem::path& target,
        std::size_t max_bytes = MAX_WORKFLOW_FILE_BYTES
);

AtomicWriteOutcome atomic_write_regular_file(
        const std::filesystem::path& target,
        const std::string& bytes,
        bool allow_overwrite,
        const std::string& expected_existing_sha256 = ""
);

AtomicWriteOutcome atomic_rename_regular_file(
        const std::filesystem::path& source,
        const std::filesystem::path& target,
        bool allow_overwrite
);

AtomicWriteOutcome atomic_delete_regular_file(
        const std::filesystem::path& target,
        const std::string& expected_sha256 = ""
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_ATOMICFILE_H_
