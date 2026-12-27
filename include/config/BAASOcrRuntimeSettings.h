#ifndef BAAS_CPP_CONFIG_BAASOCRRUNTIMESETTINGS_H_
#define BAAS_CPP_CONFIG_BAASOCRRUNTIMESETTINGS_H_

#include <filesystem>
#include <string>

#include "RuntimePaths.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASOcrServerEndpoint {
    std::string host = "127.0.0.1";
    int port = 1145;
};

// Pure read-only loader for global_setting.json (never creates or mutates files on disk).
struct BAASOcrRuntimeSettings {
    int gpu_id = -1;
    int num_thread = 4;
    bool enable_cpu_memory_arena = false;
    BAASOcrServerEndpoint server;
    int log_flush_interval_ms = 1000;
    std::filesystem::path loaded_from;
    bool loaded_from_file = false;

    // Parse settings from a JSON string; ignores unknown keys and tolerates missing optional keys.
    [[nodiscard]] static BAASOcrRuntimeSettings load_from_json_string(const std::string& json_text);

    // Load from a specific JSON file without modifying it. Returns defaults if file does not exist.
    // Throws ValueError if the file exists but cannot be read or contains malformed JSON.
    [[nodiscard]] static BAASOcrRuntimeSettings load_from_file(const std::filesystem::path& file_path);

    // Probe config/global_setting.json then resource/global_setting.json without writing to disk.
    [[nodiscard]] static BAASOcrRuntimeSettings load_from_paths(const RuntimePaths& paths);

    // Non-throwing variant of load_from_paths; falls back to defaults and logs a warning on parse error.
    [[nodiscard]] static BAASOcrRuntimeSettings load_or_default(const RuntimePaths& paths) noexcept;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CONFIG_BAASOCRRUNTIMESETTINGS_H_
