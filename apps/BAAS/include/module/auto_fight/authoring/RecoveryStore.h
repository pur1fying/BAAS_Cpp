#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_RECOVERYSTORE_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_RECOVERYSTORE_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct RecoveryRecord {
    std::string draft_id;
    std::string relative_path;
    std::string server;
    std::string language;
    std::uint64_t revision = 0;
    std::string source_sha256;
    std::string raw_json;
    std::string lifecycle = "open"; // "open" | "committed" | "aborted"
    std::string record_sha256;
};

class RecoveryStore {
public:
    explicit RecoveryStore(std::filesystem::path recovery_dir);

    [[nodiscard]] bool save_record(RecoveryRecord& record, std::string& out_error) const;

    [[nodiscard]] std::optional<RecoveryRecord> load_record(
            const std::string& draft_id,
            std::string& out_error
    ) const;

    [[nodiscard]] std::vector<RecoveryRecord> list_open_records() const;

private:
    std::filesystem::path record_path_for(const std::string& draft_id) const;

    std::filesystem::path recovery_dir_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_RECOVERYSTORE_H_
