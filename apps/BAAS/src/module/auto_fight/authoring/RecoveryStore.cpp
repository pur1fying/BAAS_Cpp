#include "module/auto_fight/authoring/RecoveryStore.h"

#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "module/auto_fight/authoring/AtomicFile.h"
#include "module/auto_fight/workflow/AuthoringHash.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::string compute_record_digest(const RecoveryRecord& rec)
{
    nlohmann::ordered_json payload = {
        {"draft_id", rec.draft_id},
        {"relative_path", rec.relative_path},
        {"server", rec.server},
        {"language", rec.language},
        {"revision", rec.revision},
        {"source_sha256", rec.source_sha256},
        {"raw_json", rec.raw_json},
        {"lifecycle", rec.lifecycle},
    };
    return sha256_hex(payload.dump());
}

} // namespace

RecoveryStore::RecoveryStore(std::filesystem::path recovery_dir)
    : recovery_dir_(std::move(recovery_dir))
{
}

std::filesystem::path RecoveryStore::record_path_for(const std::string& draft_id) const
{
    return recovery_dir_ / (draft_id + ".recovery.json");
}

bool RecoveryStore::save_record(RecoveryRecord& record, std::string& out_error) const
{
    record.record_sha256 = compute_record_digest(record);
    const nlohmann::ordered_json doc = {
        {"draft_id", record.draft_id},
        {"relative_path", record.relative_path},
        {"server", record.server},
        {"language", record.language},
        {"revision", record.revision},
        {"source_sha256", record.source_sha256},
        {"raw_json", record.raw_json},
        {"lifecycle", record.lifecycle},
        {"record_sha256", record.record_sha256},
    };
    const auto res = atomic_write_regular_file(record_path_for(record.draft_id), doc.dump(2) + "\n", true);
    if (!res.ok) {
        out_error = res.message;
        return false;
    }
    return true;
}

std::optional<RecoveryRecord> RecoveryStore::load_record(
        const std::string& draft_id,
        std::string& out_error
) const
{
    const auto read_res = atomic_read_regular_file(record_path_for(draft_id));
    if (!read_res.ok) {
        out_error = read_res.message;
        return std::nullopt;
    }

    nlohmann::json j = nlohmann::json::parse(read_res.bytes, nullptr, false);
    if (!j.is_object()) {
        out_error = "Corrupted recovery record JSON.";
        return std::nullopt;
    }

    RecoveryRecord rec;
    rec.draft_id = j.value("draft_id", std::string{});
    rec.relative_path = j.value("relative_path", std::string{});
    rec.server = j.value("server", std::string{"CN"});
    rec.language = j.value("language", std::string{"zh-cn"});
    rec.revision = j.value("revision", std::uint64_t{0});
    rec.source_sha256 = j.value("source_sha256", std::string{});
    rec.raw_json = j.value("raw_json", std::string{});
    rec.lifecycle = j.value("lifecycle", std::string{"open"});
    rec.record_sha256 = j.value("record_sha256", std::string{});

    if (rec.record_sha256 != compute_record_digest(rec)) {
        out_error = "Recovery record SHA-256 integrity check failed.";
        return std::nullopt;
    }
    return rec;
}

std::vector<RecoveryRecord> RecoveryStore::list_open_records() const
{
    std::vector<RecoveryRecord> out;
    std::error_code ec;
    if (!std::filesystem::exists(recovery_dir_, ec)) {
        return out;
    }
    for (const auto& entry : std::filesystem::directory_iterator(recovery_dir_, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        const std::string suffix = ".recovery.json";
        if (name.size() <= suffix.size() || name.substr(name.size() - suffix.size()) != suffix) {
            continue;
        }
        const std::string id = name.substr(0, name.size() - suffix.size());
        std::string ignored;
        auto loaded = load_record(id, ignored);
        if (loaded.has_value() && loaded->lifecycle == "open") {
            out.push_back(std::move(*loaded));
        }
    }
    return out;
}

BAAS_NAMESPACE_END
