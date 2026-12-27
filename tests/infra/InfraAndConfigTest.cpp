#include "config/BAASConfig.h"
#include "config/BAASOcrRuntimeSettings.h"
#include "config/BAASStaticConfig.h"
#include "config/BAASUserConfig.h"
#include "config/GameServer.h"

#if defined(OPENCV_ALL_HPP) || defined(OPENCV_CORE_HPP) || defined(CV_VERSION)
#error "BAASConfig headers must not transitively include OpenCV!"
#endif
#if defined(SPDLOG_VERSION) || defined(SPDLOG_H)
#error "BAASConfig headers must not transitively include spdlog!"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "BAASExceptions.h"
#include "BAASExternalIPC.h"
#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "RuntimePaths.h"
#include "ThreadPool.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASChronoUtil.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASRandomUtil.h"
#include "utils/BAASTextUtil.h"

namespace {

void require(
        bool condition,
        const std::string& message,
        const char* file,
        int line
)
{
    if (!condition) {
        throw std::runtime_error(
                std::string(file) + ":" + std::to_string(line) + " assertion failed: " + message
        );
    }
}

#define REQUIRE(cond, msg) require((cond), (msg), __FILE__, __LINE__)

template <typename ExceptionType, typename Callable>
void require_throws(
        Callable&& fn,
        const std::string& context,
        const char* file,
        int line
)
{
    bool caught_expected = false;
    try {
        fn();
    } catch (const ExceptionType&) {
        caught_expected = true;
    } catch (const std::exception& other) {
        throw std::runtime_error(
                std::string(file) + ":" + std::to_string(line) + " wrong exception for " +
                context + ": " + other.what()
        );
    }
    if (!caught_expected) {
        throw std::runtime_error(
                std::string(file) + ":" + std::to_string(line) + " expected exception not thrown for " +
                context
        );
    }
}

#define REQUIRE_THROWS(Exc, fn, ctx) require_throws<Exc>((fn), (ctx), __FILE__, __LINE__)

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& prefix)
    {
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                (prefix + "_" + std::to_string(stamp) + "_" +
                 std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999)));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return path_;
    }

private:
    std::filesystem::path path_;
};

class ScopedCurrentPath {
public:
    explicit ScopedCurrentPath(const std::filesystem::path& next_cwd)
        : prev_cwd_(std::filesystem::current_path())
    {
        std::filesystem::current_path(next_cwd);
    }

    ~ScopedCurrentPath()
    {
        std::error_code ec;
        std::filesystem::current_path(prev_cwd_, ec);
    }

    ScopedCurrentPath(const ScopedCurrentPath&) = delete;
    ScopedCurrentPath& operator=(const ScopedCurrentPath&) = delete;

private:
    std::filesystem::path prev_cwd_;
};

void test_exception_hierarchy_and_message_lifetime()
{
    auto throw_from_temp_string = []() {
        std::string transient = "dynamic_error_payload_";
        transient += std::to_string(12345);
        throw baas::KeyError(transient);
    };

    bool caught_as_baas = false;
    try {
        throw_from_temp_string();
    } catch (const baas::BAASException& ex) {
        caught_as_baas = true;
        REQUIRE(
                std::string(ex.what()) == "dynamic_error_payload_12345",
                "BAASException::what() must preserve owned string message"
        );
    }
    REQUIRE(caught_as_baas, "KeyError must inherit BAASException");

    baas::TooManyClicksAtOnePlaceError click_err("same_spot_limit");
    const std::runtime_error& as_runtime = click_err;
    REQUIRE(
            std::string(as_runtime.what()) == "same_spot_limit",
            "TooManyClicksAtOnePlaceError must override what() via std::runtime_error"
    );

    baas::TooManyClicksBetweenTwoClicksError pair_err("pair_limit");
    REQUIRE(
            std::string(pair_err.what()) == "pair_limit",
            "TooManyClicksBetweenTwoClicksError must preserve message"
    );
}

void test_logger_null_and_stderr_modes_create_no_output_dir()
{
    ScopedTempDir temp_dir("baas_logger_test");
    ScopedCurrentPath cwd_guard(temp_dir.path());

    baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(temp_dir.path()));

    const auto probe_log = baas::baas_get_logger("test.infra");
    {
        baas::BAASLogConfig null_cfg;
        null_cfg.mode = baas::BAASLogMode::NULL_SINK;
        null_cfg.role = "test";
        baas::BAASLogSystemGuard guard(null_cfg);
        REQUIRE(baas::BAASLogSystem::is_initialized(), "BAASLogSystem must report initialized in NULL_SINK mode");
        BAAS_LOG_INFO(probe_log, "suppressed.info", "path", temp_dir.path());
        BAAS_LOG_WARN(probe_log, "suppressed.warn");
        BAAS_LOG_ERROR(probe_log, "suppressed.error");
        baas::BAASLogSystem::flush();
    }

    {
        baas::BAASLogConfig stderr_cfg;
        stderr_cfg.mode = baas::BAASLogMode::STDERR_ONLY;
        stderr_cfg.stderr_format = baas::BAASLogFormat::TEXT;
        stderr_cfg.default_level = baas::BAASLogLevel::OFF;
        stderr_cfg.stderr_level = baas::BAASLogLevel::OFF;
        stderr_cfg.role = "stderr_probe";
        baas::BAASLogSystemGuard guard(stderr_cfg);
        BAAS_LOG_INFO(probe_log, "muted.stderr_probe");
        baas::BAASLogSystem::flush();
    }

    REQUIRE(
            !std::filesystem::exists(temp_dir.path() / "output"),
            "NULL_SINK and STDERR_ONLY modes must never create ./output directory"
    );
}

void test_baas_config_remove_replace_types_and_parse_errors()
{
    ScopedTempDir temp_dir("baas_config_test");
    baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(temp_dir.path()));

    // 1. Deep remove() preserves sibling keys, parent objects, and sibling branches.
    nlohmann::json initial = {
        {"name", "alpha"},
        {"emulator", {
            {"serial", "127.0.0.1:16384"},
            {"server", "CN"},
            {"nested", {
                {"drop_me", 42},
                {"keep_me", 99}
            }}
        }},
        {"script", {
            {"screenshot_interval", 0.3}
        }},
        {"arr", {10, 20, 30}}
    };
    baas::BAASConfig cfg(initial);

    cfg.remove("/emulator/nested/drop_me");
    REQUIRE(!cfg.contains("/emulator/nested/drop_me"), "Removed deep key must be absent");
    REQUIRE(cfg.getInt("/emulator/nested/keep_me") == 99, "Sibling leaf key must remain intact");
    REQUIRE(
            cfg.getString("/emulator/serial") == "127.0.0.1:16384",
            "Parent sibling /emulator/serial must remain intact"
    );
    REQUIRE(cfg.getString("name") == "alpha", "Top-level sibling must remain intact");
    REQUIRE(
            cfg.getDouble("/script/screenshot_interval") == 0.3,
            "Unrelated top-level branch /script must remain intact"
    );

    cfg.remove("/arr/1");
    REQUIRE(cfg.get_array_size("arr") == 2, "Removing array element must shrink array by 1");
    REQUIRE(cfg.getInt("/arr/0") == 10 && cfg.getInt("/arr/1") == 30, "Remaining array items must match");

    cfg.remove("script");
    REQUIRE(!cfg.contains("script"), "Top-level remove must erase key");
    REQUIRE(cfg.contains("emulator"), "Top-level remove must preserve siblings");

    REQUIRE_THROWS(
            baas::KeyError,
            [&]() { cfg.remove("/emulator/does_not_exist"); },
            "remove non-existent deep key"
    );

    // 2. replace() equal value & changed value on both plain keys and JSON pointers.
    cfg.replace("name", std::string("alpha"));
    REQUIRE(cfg.getString("name") == "alpha", "replace() with equal top-level value must not throw or corrupt");

    cfg.replace("name", std::string("beta"));
    REQUIRE(cfg.getString("name") == "beta", "replace() with new top-level value must update");

    cfg.replace("/emulator/serial", std::string("127.0.0.1:16384"));
    REQUIRE(
            cfg.getString("/emulator/serial") == "127.0.0.1:16384",
            "replace() with equal pointer value must succeed"
    );

    cfg.replace("/emulator/serial", std::string("127.0.0.1:5555"));
    REQUIRE(
            cfg.getString("/emulator/serial") == "127.0.0.1:5555",
            "replace() with changed pointer value must update"
    );

    REQUIRE_THROWS(
            baas::KeyError,
            [&]() { cfg.replace("missing_top_key", 1); },
            "replace missing top-level key"
    );
    REQUIRE_THROWS(
            baas::KeyError,
            [&]() { cfg.replace("/emulator/missing_ptr", 1); },
            "replace missing pointer key"
    );

    // 3. Numeric/boolean-like strings ("5554", "001", "true", "null") stay strings on file load,
    //    read constructor does not rewrite file, and getVec3b returns std::array<uint8_t, 3>.
    const std::filesystem::path profile_dir = temp_dir.path() / "config" / "test_profile";
    std::filesystem::create_directories(profile_dir);
    const std::filesystem::path user_cfg_file = profile_dir / "config.json";
    const std::string raw_json_text =
            "{\n"
            "  \"adb_port\": \"5554\",\n"
            "  \"padded_id\": \"001\",\n"
            "  \"bool_str\": \"true\",\n"
            "  \"null_str\": \"null\",\n"
            "  \"rgb\": [12, 34, 56]\n"
            "}";
    {
        std::ofstream out(user_cfg_file, std::ios::binary);
        out << raw_json_text;
    }

    baas::BAASUserConfig loaded(std::filesystem::path("test_profile/config.json"));
    REQUIRE(
            loaded.value_type("adb_port") == nlohmann::json::value_t::string &&
            loaded.getString("adb_port") == "5554",
            "Numeric string '5554' must remain std::string"
    );
    REQUIRE(
            loaded.value_type("padded_id") == nlohmann::json::value_t::string &&
            loaded.getString("padded_id") == "001",
            "Zero-padded string '001' must remain std::string"
    );
    REQUIRE(
            loaded.value_type("bool_str") == nlohmann::json::value_t::string &&
            loaded.getString("bool_str") == "true",
            "String 'true' must not be coerced to boolean"
    );
    REQUIRE(
            loaded.value_type("null_str") == nlohmann::json::value_t::string &&
            loaded.getString("null_str") == "null",
            "String 'null' must not be coerced to null"
    );

    const std::array<std::uint8_t, 3> expected_rgb{12, 34, 56};
    REQUIRE(loaded.getVec3b("rgb") == expected_rgb, "getVec3b('rgb') must return std::array<uint8_t, 3>");
    REQUIRE(loaded.getVec3b("/rgb") == expected_rgb, "getVec3b('/rgb') must return std::array<uint8_t, 3>");

    std::string disk_after_read;
    {
        std::ifstream in(user_cfg_file, std::ios::binary);
        disk_after_read.assign(
                std::istreambuf_iterator<char>(in),
                std::istreambuf_iterator<char>()
        );
    }
    REQUIRE(
            disk_after_read == raw_json_text,
            "Read constructor must not implicitly call save() and rewrite disk bytes"
    );
    REQUIRE(
            !std::filesystem::exists(temp_dir.path() / "output" / "config_modify_history"),
            "modify_history directory must never be created"
    );

    // 4. Malformed JSON throws ValueError instead of silently continuing with empty config.
    const std::filesystem::path broken_file = temp_dir.path() / "broken.json";
    {
        std::ofstream out(broken_file);
        out << "{ \"unterminated\": [1, 2 ";
    }
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() {
                baas::BAASConfig broken(broken_file, false);
                (void)broken;
            },
            "malformed JSON file parse"
    );
}

void test_concurrent_config_update()
{
    const nlohmann::json template_json = {
        {"name", "default"},
        {"emulator", {
            {"serial", "127.0.0.1:16384"},
            {"control_method", "nemu"},
            {"screenshot_method", "nemu"}
        }},
        {"script", {
            {"screenshot_interval", 0.3},
            {"show_image_compare_log", false}
        }}
    };
    const nlohmann::json rename_json = {
        {"/emulator/old_serial", "/emulator/serial"}
    };

    const baas::BAASUserConfig shared_template(template_json);
    const baas::BAASConfig shared_renames(rename_json);
    baas::config_template = &shared_template;
    baas::config_name_change = &shared_renames;

    constexpr int kThreadCount = 16;
    constexpr int kIterationsPerThread = 40;
    std::atomic<int> failure_count{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);

    for (int t = 0; t < kThreadCount; ++t) {
        workers.emplace_back([&, t]() {
            try {
                for (int iter = 0; iter < kIterationsPerThread; ++iter) {
                    const std::string expected_serial =
                            "127.0.0.1:" + std::to_string(16000 + t * 100 + iter);
                    nlohmann::json user_json = {
                        {"emulator", {
                            {"old_serial", expected_serial}
                        }},
                        {"obsolete_section", {
                            {"stale_flag", true}
                        }}
                    };
                    baas::BAASUserConfig user_cfg(user_json);
                    user_cfg.update_name();
                    user_cfg.config_update();

                    if (user_cfg.contains("/obsolete_section/stale_flag") ||
                        user_cfg.getString("/emulator/serial") != expected_serial ||
                        user_cfg.getString("/emulator/control_method") != "nemu" ||
                        user_cfg.getDouble("/script/screenshot_interval") != 0.3) {
                        failure_count.fetch_add(1);
                    }
                }
            } catch (...) {
                failure_count.fetch_add(1);
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }

    REQUIRE(failure_count.load() == 0, "Concurrent config_update() + update_name() must have zero races");
    REQUIRE(
            shared_template.get_config() == template_json,
            "Read-only config_template must remain completely unmodified"
    );

    baas::config_template = nullptr;
    baas::config_name_change = nullptr;
}

void test_thread_pool_rapid_submit_and_shutdown()
{
    // Pool auto-initializes in constructor; destruction without any submissions must not block or crash.
    {
        baas::ThreadPool idle_pool(3);
    }

    // Auto-initialized pool executes tasks immediately without requiring a separate init() call,
    // and destructor drains all queued tasks cleanly even without an explicit shutdown() call.
    {
        std::atomic<int> completed_on_dtor{0};
        std::vector<std::future<int>> futures;
        constexpr int kDtorTasks = 64;
        futures.reserve(kDtorTasks);
        {
            baas::ThreadPool pool(4);
            for (int i = 0; i < kDtorTasks; ++i) {
                futures.push_back(pool.submit([i, &completed_on_dtor]() {
                    completed_on_dtor.fetch_add(1, std::memory_order_relaxed);
                    return i * 5 + 1;
                }));
            }
            // No explicit pool.shutdown(); ~ThreadPool() must drain every queued task.
        }
        REQUIRE(
                completed_on_dtor.load() == kDtorTasks,
                "ThreadPool destructor must drain all already-queued tasks cleanly"
        );
        for (int i = 0; i < kDtorTasks; ++i) {
            REQUIRE(
                    futures[static_cast<std::size_t>(i)].get() == i * 5 + 1,
                    "Every future submitted before ~ThreadPool() must carry its result"
            );
        }
    }

    // Legacy init() remains an idempotent no-op, and rapid submit + explicit shutdown drains all tasks.
    for (int round = 0; round < 40; ++round) {
        baas::ThreadPool pool(4);
        pool.init();
        pool.init();

        constexpr int kTaskCount = 64;
        std::vector<std::future<int>> futures;
        futures.reserve(kTaskCount);
        for (int i = 0; i < kTaskCount; ++i) {
            futures.push_back(pool.submit([i, round]() {
                return i * 3 + round;
            }));
        }

        pool.shutdown();
        pool.shutdown();

        for (int i = 0; i < kTaskCount; ++i) {
            REQUIRE(
                    futures[static_cast<std::size_t>(i)].get() == i * 3 + round,
                    "Every queued ThreadPool task must complete before shutdown finishes"
            );
        }

        // Submitting after shutdown() must throw RuntimeError and release captured resources immediately.
        auto rejected_payload = std::make_shared<int>(99);
        std::weak_ptr<int> rejected_obs(rejected_payload);
        REQUIRE_THROWS(
                baas::RuntimeError,
                [&]() {
                    (void)pool.submit([payload = std::move(rejected_payload)]() {
                        return *payload;
                    });
                },
                "ThreadPool::submit after shutdown must throw RuntimeError"
        );
        REQUIRE(
                rejected_obs.expired(),
                "Rejected submit after shutdown must not leak captured shared_ptr"
        );
    }

    // Idle workers must release captured shared_ptr objects immediately upon task completion
    // (both normal return and exception) without waiting for subsequent tasks or pool shutdown.
    {
        baas::ThreadPool pool(4);

        std::vector<std::weak_ptr<int>> observers;
        std::vector<std::future<void>> futures;
        observers.reserve(8);
        futures.reserve(8);
        for (int i = 0; i < 8; ++i) {
            auto payload = std::make_shared<int>(i);
            observers.emplace_back(payload);
            futures.push_back(pool.submit([payload, i]() {
                if (i % 2 == 1) {
                    throw std::runtime_error("simulated task error");
                }
                (void)*payload;
            }));
        }

        for (std::size_t i = 0; i < futures.size(); ++i) {
            bool threw = false;
            try {
                futures[i].get();
            } catch (const std::runtime_error&) {
                threw = true;
            }
            REQUIRE(
                    threw == (i % 2 == 1),
                    "ThreadPool exception propagation must match throwing tasks"
            );
        }

        for (const auto& observer : observers) {
            REQUIRE(
                    observer.expired(),
                    "ThreadPool worker must not retain captured shared_ptr after future.get() returns"
            );
        }

        pool.shutdown();
    }
}

void test_external_ipc_shm_roundtrip_and_error_safety()
{
    // 1. Verify Shared_Memory_Error::what() retains owned string storage after stack frame exits.
    auto make_shm_error = []() -> baas::Shared_Memory_Error {
        std::string dynamic_msg = "shm_failure_code_";
        dynamic_msg += std::to_string(987654);
        return baas::Shared_Memory_Error(dynamic_msg);
    };
    const baas::Shared_Memory_Error err = make_shm_error();
    REQUIRE(
            std::string(err.what()) == "shm_failure_code_987654",
            "Shared_Memory_Error::what() must never return a dangling pointer"
    );

    bool caught_zero_size = false;
    try {
        baas::shm_core invalid_shm("baas_unit_invalid_zero", 0, nullptr);
        (void)invalid_shm;
    } catch (const baas::Shared_Memory_Error& ex) {
        caught_zero_size = std::string(ex.what()).find("zero size") != std::string::npos;
    }
    REQUIRE(caught_zero_size, "Creating new shm with size 0 must throw Shared_Memory_Error with valid message");

    // 2. Roundtrip C ABI create / query size / write / read / release without handle or view leaks.
#ifdef _WIN32
    const std::string shm_name =
            "baas_ipc_test_" + std::to_string(baas::BAASRandomUtil::genRandInt(10000, 999999));
#else
    const std::string shm_name =
            "/baas_ipc_test_" + std::to_string(baas::BAASRandomUtil::genRandInt(10000, 999999));
#endif

    std::array<unsigned char, 256> write_buf{};
    for (std::size_t i = 0; i < write_buf.size(); ++i) {
        write_buf[i] = static_cast<unsigned char>((i * 7 + 13) & 0xFF);
    }

    void* handle = get_shared_memory(shm_name.c_str(), write_buf.size(), write_buf.data());
    REQUIRE(handle != nullptr, "get_shared_memory must create segment");
    REQUIRE(shared_memory_exists(shm_name.c_str()), "shared_memory_exists must return true while active");

    for (int i = 0; i < 16; ++i) {
        REQUIRE(
                get_shared_memory_size(shm_name.c_str()) >= write_buf.size(),
                "get_shared_memory_size must return mapped region size >= requested size"
        );
    }

    std::array<unsigned char, 256> read_buf{};
    REQUIRE(
            get_shared_memory_data(shm_name.c_str(), read_buf.data(), read_buf.size()) == 0,
            "get_shared_memory_data must return 0"
    );
    REQUIRE(read_buf == write_buf, "Shared memory readback payload must match written bytes");

    write_buf[0] = 0xAB;
    write_buf[255] = 0xCD;
    REQUIRE(
            set_shared_memory_data(shm_name.c_str(), write_buf.size(), write_buf.data()) == 0,
            "set_shared_memory_data must succeed"
    );
    REQUIRE(
            get_shared_memory_data(shm_name.c_str(), read_buf.data(), read_buf.size()) == 0 &&
            read_buf[0] == 0xAB && read_buf[255] == 0xCD,
            "Updated shared memory bytes must be visible"
    );

    REQUIRE(
            release_shared_memory(shm_name.c_str()) == 0,
            "release_shared_memory must succeed"
    );
    REQUIRE(
            !shared_memory_exists(shm_name.c_str()),
            "Segment must no longer exist after release_shared_memory (no leaked mapped views)"
    );

    // Null pointer safety across extern "C" boundary.
    REQUIRE(get_shared_memory(nullptr, 64, nullptr) == nullptr, "Null name get_shared_memory must return nullptr");
    REQUIRE(!shared_memory_exists(nullptr), "Null name shared_memory_exists must return false");
    REQUIRE(get_shared_memory_size(nullptr) == 0, "Null name get_shared_memory_size must return 0");
    REQUIRE(release_shared_memory(nullptr) == -1, "Null name release_shared_memory must return -1");

    // 3. Concurrent Shared_Memory map access across 8 threads.
    std::atomic<int> ipc_failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
#ifdef _WIN32
            const std::string seg = "baas_ipc_mt_" + std::to_string(t) + "_" +
                                    std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999));
#else
            const std::string seg = "/baas_ipc_mt_" + std::to_string(t) + "_" +
                                    std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999));
#endif
            std::array<unsigned char, 64> payload{};
            payload.fill(static_cast<unsigned char>(t + 1));
            if (baas::Shared_Memory::get_shared_memory(seg, payload.size(), payload.data()) == nullptr) {
                ipc_failures.fetch_add(1);
                return;
            }
            std::array<unsigned char, 64> check{};
            if (baas::Shared_Memory::get_shared_memory_data(seg, check.data(), check.size()) != 0 ||
                check != payload) {
                ipc_failures.fetch_add(1);
            }
            if (baas::Shared_Memory::release_shared_memory(seg) != 0) {
                ipc_failures.fetch_add(1);
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    baas::Shared_Memory::release_all();
    REQUIRE(ipc_failures.load() == 0, "Concurrent Shared_Memory operations must succeed without races");
}

void test_external_ipc_raii_no_truncate_and_pinning()
{
    static_assert(!std::is_copy_constructible_v<baas::shm_core>);
    static_assert(!std::is_copy_assignable_v<baas::shm_core>);
    static_assert(std::is_move_constructible_v<baas::shm_core>);
    static_assert(std::is_move_assignable_v<baas::shm_core>);
    static_assert(!std::is_copy_constructible_v<baas::ShmMappingHandle>);
    static_assert(!std::is_copy_assignable_v<baas::ShmMappingHandle>);
    static_assert(std::is_move_constructible_v<baas::ShmMappingHandle>);
    static_assert(std::is_move_assignable_v<baas::ShmMappingHandle>);

    const auto make_name = [](const std::string& tag) {
        const std::string suffix =
                tag + "_" + std::to_string(baas::BAASRandomUtil::genRandInt(10000, 999999));
#ifdef _WIN32
        return "baas_ipc_" + suffix;
#else
        return "/baas_ipc_" + suffix;
#endif
    };

    // 1. Move-only RAII transfers ownership cleanly and double safe_release() is idempotent.
    const std::string move_name = make_name("move");
    std::vector<unsigned char> init_payload(256, 0x5A);
    init_payload[0] = 0x11;
    init_payload[255] = 0xEE;
    {
        baas::shm_core a(move_name, init_payload.size(), init_payload.data(), true);
        REQUIRE(a.is_owner(), "Exclusive shm_core creator must be marked owner");
        REQUIRE(a.get_data() != nullptr && a.size >= init_payload.size(), "Mapped buffer must be valid");

        baas::shm_core b(std::move(a));
        REQUIRE(a.get_data() == nullptr && a.size == 0 && !a.is_owner(), "Moved-from shm_core must be empty");
        REQUIRE(b.is_owner() && b.get_data() != nullptr, "Move-constructed shm_core must own mapping");
        REQUIRE(b.get_data()[0] == 0x11 && b.get_data()[255] == 0xEE, "Payload must survive move construction");

        baas::shm_core c;
        c = std::move(b);
        REQUIRE(b.get_data() == nullptr && !b.is_owner(), "Move-assigned-from shm_core must be empty");
        REQUIRE(c.is_owner() && c.get_data() != nullptr, "Move-assigned shm_core must own mapping");
        REQUIRE(c.get_data()[0] == 0x11 && c.get_data()[255] == 0xEE, "Payload must survive move assignment");

        // Double safe_release() + destructor must not double-close or double-unlink.
        c.safe_release();
        c.safe_release();
        REQUIRE(!c.is_owner() && c.get_data() == nullptr && c.size == 0, "safe_release must clear shm_core");
    }
    REQUIRE(!shared_memory_exists(move_name.c_str()), "Segment must not exist after owner release");

    // 2. Existing SHM must NEVER be truncated or claimed as created_by_self by a second opener.
    const std::string exist_name = make_name("notrunc");
    std::vector<unsigned char> large_payload(8192, 0x33);
    large_payload[0] = 0xDE;
    large_payload[8000] = 0xAD;
    large_payload[8191] = 0xBE;
    {
        baas::shm_core owner(exist_name, large_payload.size(), large_payload.data(), true);
        REQUIRE(owner.is_owner(), "First exclusive creator must own segment");
        REQUIRE(owner.size >= 8192, "Owner mapping size must be >= 8192");

        // Exclusive duplicate creation must fail without harming owner.
        REQUIRE_THROWS(
                baas::Shared_Memory_Error,
                [&]() {
                    baas::shm_core dup(exist_name, 4096, nullptr, true);
                    (void)dup;
                },
                "exclusive open of existing shm"
        );

        // Non-exclusive open with smaller requested size must attach without truncating.
        {
            baas::shm_core peer(exist_name, 64, nullptr, false);
            REQUIRE(!peer.is_owner(), "Attaching to existing SHM must NOT set created_by_self");
            REQUIRE(peer.size >= 8192, "Attaching with smaller requested size must NOT truncate existing SHM");
            REQUIRE(
                    peer.get_data()[0] == 0xDE &&
                    peer.get_data()[8000] == 0xAD &&
                    peer.get_data()[8191] == 0xBE,
                    "Existing SHM payload bytes must remain intact"
            );
        }

        // Peer teardown must NOT unlink or corrupt the owner's active SHM.
        REQUIRE(shared_memory_exists(exist_name.c_str()), "Owner SHM must remain alive after peer detaches");
        REQUIRE(
                owner.get_data()[0] == 0xDE &&
                owner.get_data()[8000] == 0xAD &&
                owner.get_data()[8191] == 0xBE,
                "Owner SHM bytes must remain intact after peer detaches"
        );
    }
    REQUIRE(!shared_memory_exists(exist_name.c_str()), "SHM must disappear once owner releases");

    // 3. Shared_Memory::get_data_ptr() returns a lifetime-pinned shared_ptr (zero UAF after release).
    const std::string pin_name = make_name("pin");
    std::array<unsigned char, 128> pin_payload{};
    for (std::size_t i = 0; i < pin_payload.size(); ++i) {
        pin_payload[i] = static_cast<unsigned char>((i * 11 + 5) & 0xFF);
    }
    REQUIRE(
            baas::Shared_Memory::get_shared_memory(pin_name, pin_payload.size(), pin_payload.data()) != nullptr,
            "get_shared_memory must succeed for pinning test"
    );
    std::shared_ptr<unsigned char> pinned = baas::Shared_Memory::get_data_ptr(pin_name);
    REQUIRE(pinned != nullptr, "get_data_ptr must return valid shared_ptr while registered");

    REQUIRE(
            baas::Shared_Memory::release_shared_memory(pin_name) == 0,
            "release_shared_memory must remove registry entry"
    );
    REQUIRE(
            baas::Shared_Memory::get_data_ptr(pin_name) == nullptr,
            "get_data_ptr must return null after segment is removed from registry"
    );
    // Pinned view must remain safely readable with intact payload even after release_shared_memory().
    for (std::size_t i = 0; i < pin_payload.size(); ++i) {
        REQUIRE(
                pinned.get()[i] == pin_payload[i],
                "Pinned get_data_ptr buffer must remain readable until shared_ptr is released"
        );
    }
    pinned.reset();
    REQUIRE(
            !shared_memory_exists(pin_name.c_str()),
            "OS mapping must release once final pinned get_data_ptr handle drops"
    );

    // 4. Concurrent open/close contention on the same segment name must not race or crash.
    const std::string race_name = make_name("race");
    std::atomic<int> race_errors{0};
    std::vector<std::thread> racers;
    racers.reserve(6);
    for (int t = 0; t < 6; ++t) {
        racers.emplace_back([&, t]() {
            for (int iter = 0; iter < 25; ++iter) {
                try {
                    baas::shm_core seg(race_name, 512, nullptr, false);
                    if (seg.get_data() == nullptr || seg.size < 512) {
                        race_errors.fetch_add(1);
                    }
                    seg.get_data()[t % 64] = static_cast<unsigned char>(iter & 0xFF);
                } catch (const baas::Shared_Memory_Error&) {
                    // Acceptable transient contention under rapid concurrent create/unlink cycles.
                } catch (...) {
                    race_errors.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : racers) {
        th.join();
    }
    REQUIRE(race_errors.load() == 0, "Concurrent shm_core open/close must never corrupt or throw unexpected errors");
    // 5. Embedded NUL in shared memory name must be rejected cleanly.
    const std::string nul_name("baas_ipc_foo\0bar", 16);
    REQUIRE_THROWS(
            baas::Shared_Memory_Error,
            [&]() {
                baas::shm_core bad_nul(nul_name, 64, nullptr, true);
                (void)bad_nul;
            },
            "shm_core with embedded NUL must throw Shared_Memory_Error"
    );
    REQUIRE(
            baas::Shared_Memory::get_shared_memory(nul_name, 64, nullptr) == nullptr,
            "Shared_Memory::get_shared_memory with embedded NUL must return nullptr"
    );

    // 6. Concurrent multi-segment set/get_shared_memory_data outside global lock.
    constexpr int kSegCount = 8;
    constexpr std::size_t kSegBytes = 4096;
    std::vector<std::string> seg_names;
    seg_names.reserve(kSegCount);
    for (int s = 0; s < kSegCount; ++s) {
        seg_names.push_back(make_name("mt_seg_" + std::to_string(s)));
        REQUIRE(
                baas::Shared_Memory::get_shared_memory(seg_names.back(), kSegBytes, nullptr) != nullptr,
                "Failed to create multi-segment test SHM"
        );
    }
    std::atomic<int> multi_seg_errors{0};
    std::vector<std::thread> seg_workers;
    seg_workers.reserve(kSegCount);
    for (int s = 0; s < kSegCount; ++s) {
        seg_workers.emplace_back([&, s]() {
            std::vector<unsigned char> wbuf(kSegBytes);
            std::vector<unsigned char> rbuf(kSegBytes);
            for (int iter = 0; iter < 50; ++iter) {
                const auto fill_val = static_cast<unsigned char>((s * 31 + iter * 7) & 0xFF);
                std::fill(wbuf.begin(), wbuf.end(), fill_val);
                if (baas::Shared_Memory::set_shared_memory_data(seg_names[static_cast<std::size_t>(s)], kSegBytes, wbuf.data()) != 0 ||
                    baas::Shared_Memory::get_shared_memory_data(seg_names[static_cast<std::size_t>(s)], rbuf.data(), kSegBytes) != 0 ||
                    rbuf != wbuf) {
                    multi_seg_errors.fetch_add(1);
                    break;
                }
            }
        });
    }
    for (auto& th : seg_workers) {
        th.join();
    }
    for (const auto& sname : seg_names) {
        REQUIRE(
                baas::Shared_Memory::release_shared_memory(sname) == 0,
                "Failed to release multi-segment test SHM"
        );
    }
    REQUIRE(multi_seg_errors.load() == 0, "Concurrent multi-segment set/get_shared_memory_data failed");
}

void test_image_resource_concurrency_non_poisoning_and_clear()
{
    ScopedTempDir temp_dir("baas_img_res_test");
    const auto prev_paths = baas::runtime_paths();
    baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(temp_dir.path()));

    auto* res = baas::BAASImageResource::get_instance();
    res->clear();

    const auto write_png = [](const std::filesystem::path& file_path, cv::Scalar bgr) {
        std::filesystem::create_directories(file_path.parent_path());
        cv::Mat img(12, 16, CV_8UC3, bgr);
        std::vector<unsigned char> encoded;
        REQUIRE(cv::imencode(".png", img, encoded), "imencode png for test resource");
        std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
    };

    // Create valid shared template.
    const auto shared_root = temp_dir.path() / "resource" / "image" / "shared";
    write_png(shared_root / "common" / "shared_ok.png", cv::Scalar(10, 20, 30));
    std::filesystem::create_directories(shared_root / "image_info");
    {
        std::ofstream ofs(shared_root / "image_info" / "common.json");
        ofs << R"({"group":"common","path":"common","image":{"shared_ok":{"region":[0,0,16,12]}}})";
    }

    // Create CN/zh-cn with one valid JSON and one malformed JSON to test exception non-poisoning.
    const auto cn_root = temp_dir.path() / "resource" / "image" / "CN" / "zh-cn";
    write_png(cn_root / "grp" / "good_item.png", cv::Scalar(40, 80, 120));
    write_png(cn_root / "grp" / "fixed_item.png", cv::Scalar(120, 80, 40));
    std::filesystem::create_directories(cn_root / "image_info");
    {
        std::ofstream ofs(cn_root / "image_info" / "01_good.json");
        ofs << R"({"group":"grp","path":"grp","image":{"good_item":{"region":[0,0,16,12]}}})";
    }
    const auto broken_json = cn_root / "image_info" / "02_broken.json";
    {
        std::ofstream ofs(broken_json);
        ofs << "{ \"group\": \"grp\", \"broken\": [1, 2 ";
    }

    // 1. Failed load throws and must NOT poison scope or leak partial images or sentinel keys.
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { res->load("CN", "zh-cn"); },
            "load with malformed JSON must throw ValueError"
    );
    REQUIRE(!res->is_scope_loaded("CN", "zh-cn"), "Failed scope load must NOT mark scope loaded");
    REQUIRE(
            !res->is_loaded("CN.zh-cn.grp.good_item"),
            "Failed scope load must NOT commit partial images from earlier files"
    );

    std::vector<std::string> keys_after_fail;
    res->keys(keys_after_fail);
    for (const auto& k : keys_after_fail) {
        REQUIRE(k != "shared.." && k != "CN.zh-cn..", "Fake sentinel keys must never pollute images_");
    }

    // 2. After fixing the broken JSON, retry load() must succeed completely.
    {
        std::ofstream ofs(broken_json, std::ios::trunc);
        ofs << R"({"group":"grp","path":"grp","image":{"fixed_item":{"region":[0,0,16,12]}}})";
    }
    res->load("CN", "zh-cn");
    REQUIRE(res->is_scope_loaded("shared"), "shared scope must be recorded loaded");
    REQUIRE(res->is_scope_loaded("CN", "zh-cn"), "CN.zh-cn scope must be recorded loaded after retry");
    REQUIRE(res->is_loaded("shared.common.shared_ok"), "shared image must be loaded");
    REQUIRE(res->is_loaded("CN.zh-cn.grp.good_item"), "good_item must be loaded");
    REQUIRE(res->is_loaded("CN.zh-cn.grp.fixed_item"), "fixed_item must be loaded");

    std::vector<std::string> loaded_keys;
    res->keys(loaded_keys);
    REQUIRE(loaded_keys.size() == 3, "Only real image keys (no fake sentinels) should be present");

    // 3. clear() must clear both images_ and loaded_scopes_ so reload works.
    res->clear();
    res->keys(loaded_keys);
    REQUIRE(loaded_keys.empty(), "clear() must empty images_");
    REQUIRE(!res->is_scope_loaded("shared"), "clear() must clear shared from loaded_scopes_");
    REQUIRE(!res->is_scope_loaded("CN", "zh-cn"), "clear() must clear CN.zh-cn from loaded_scopes_");

    // 4. Concurrent load() + concurrent readers: every loader must see complete scope immediately upon return.
    std::atomic<int> mt_failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&]() {
            try {
                res->load("CN", "zh-cn");
                cv::Mat m1;
                cv::Mat m2;
                res->get("CN.zh-cn.grp.good_item", m1);
                res->get("CN.zh-cn.grp.fixed_item", m2);
                if (m1.empty() || m2.empty()) {
                    mt_failures.fetch_add(1);
                }
            } catch (...) {
                mt_failures.fetch_add(1);
            }
        });
    }
    for (int r = 0; r < 4; ++r) {
        threads.emplace_back([&]() {
            std::vector<std::string> local_keys;
            std::string resolved;
            for (int i = 0; i < 40; ++i) {
                res->keys(local_keys);
                (void)res->is_loaded("CN.zh-cn.grp.good_item");
                (void)res->resolve_key("CN.zh-cn.", "common.shared_ok", resolved);
                for (const auto& k : local_keys) {
                    if (k == "shared.." || k == "CN.zh-cn..") {
                        mt_failures.fetch_add(1);
                    }
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    REQUIRE(mt_failures.load() == 0, "Concurrent load() and readers must see atomic scope visibility without races");

    // 5. Concurrent load() + load_from_json() + clear() stress test:
    //    invariant: is_scope_loaded("CN", "zh-cn") => is_scope_loaded("shared") must ALWAYS hold.
    const auto good_json = cn_root / "image_info" / "01_good.json";
    for (int round = 0; round < 20; ++round) {
        res->clear();
        std::atomic<int> round_errors{0};
        std::vector<std::thread> stress_threads;
        stress_threads.reserve(6);
        for (int i = 0; i < 3; ++i) {
            stress_threads.emplace_back([&]() {
                try {
                    for (int iter = 0; iter < 10; ++iter) {
                        res->load("CN", "zh-cn");
                    }
                } catch (...) {
                    round_errors.fetch_add(1);
                }
            });
        }
        stress_threads.emplace_back([&]() {
            try {
                for (int iter = 0; iter < 10; ++iter) {
                    (void)res->load_from_json("CN", "zh-cn", good_json);
                }
            } catch (...) {
                round_errors.fetch_add(1);
            }
        });
        for (int i = 0; i < 2; ++i) {
            stress_threads.emplace_back([&]() {
                try {
                    for (int iter = 0; iter < 10; ++iter) {
                        res->clear();
                        std::this_thread::yield();
                    }
                } catch (...) {
                    round_errors.fetch_add(1);
                }
            });
        }
        for (auto& th : stress_threads) {
            th.join();
        }
        REQUIRE(round_errors.load() == 0, "Concurrent load/load_from_json/clear must not throw");
        if (res->is_scope_loaded("CN", "zh-cn")) {
            REQUIRE(
                    res->is_scope_loaded("shared"),
                    "Invariant violated: CN.zh-cn scope loaded while shared scope is missing"
            );
            REQUIRE(
                    res->is_loaded("shared.common.shared_ok"),
                    "Invariant violated: CN.zh-cn scope loaded while shared image is missing"
            );
        }
    }

    res->clear();
    baas::apply_runtime_paths(prev_paths);
}

void test_chrono_util_monotonic_and_y2038()
{
    static_assert(std::is_same_v<decltype(baas::BAASChronoUtil::monotonic_ms()), std::int64_t>);
    static_assert(std::is_same_v<decltype(baas::BAASChronoUtil::epoch_sec()), std::int64_t>);
    static_assert(std::is_same_v<decltype(baas::BAASChronoUtil::getCurrentTimeStamp()), std::int64_t>);

    const std::int64_t m0 = baas::BAASChronoUtil::monotonic_ms();
    std::int64_t prev = m0;
    for (int i = 0; i < 100; ++i) {
        const std::int64_t cur = baas::BAASChronoUtil::monotonic_ms();
        REQUIRE(cur >= prev, "monotonic_ms() must be non-decreasing");
        prev = cur;
    }
    baas::BAASChronoUtil::sleepMS(25);
    const std::int64_t m1 = baas::BAASChronoUtil::monotonic_ms();
    REQUIRE(m1 - m0 >= 15, "monotonic_ms() must advance across sleepMS");

    const std::int64_t sec_a = baas::BAASChronoUtil::epoch_sec();
    const std::int64_t sec_b = baas::BAASChronoUtil::getCurrentTimeStamp();
    const long long ms_now = baas::BAASChronoUtil::getCurrentTimeMS();
    REQUIRE(sec_a > 1700000000LL, "epoch_sec() must be a valid 64-bit Unix timestamp");
    REQUIRE(std::abs(sec_a - sec_b) <= 1, "getCurrentTimeStamp() must match epoch_sec()");
    REQUIRE(std::abs(sec_a - (ms_now / 1000LL)) <= 2, "epoch_sec() must align with getCurrentTimeMS()");
}

void test_image_util_bounds_validation()
{
    const cv::Mat empty_img;
    cv::Mat sample(10, 20, CV_8UC3, cv::Scalar(30, 60, 90)); // BGR=(30,60,90) -> RGB=(90,60,30)
    sample.at<cv::Vec3b>(0, 0) = cv::Vec3b(10, 20, 200);     // RGB=(200,20,10) at top-left
    sample.at<cv::Vec3b>(9, 19) = cv::Vec3b(250, 150, 50);   // RGB=(50,150,250) at bottom-right

    // 1. crop() strict bounds validation (must throw ValueError instead of asserting/crashing).
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::crop(empty_img, 0, 0, 1, 1); },
            "crop empty Mat"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::crop(sample, -1, 0, 5, 5); },
            "crop negative x1"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::crop(sample, 0, -1, 5, 5); },
            "crop negative y1"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::crop(sample, 5, 5, 5, 8); },
            "crop zero width"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::crop(sample, 8, 2, 4, 6); },
            "crop inverted x"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::crop(sample, baas::BAASRectangle{0, 0, 21, 10}); },
            "crop x2 beyond cols"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::crop(sample, baas::BAASRectangle{0, 0, 20, 11}); },
            "crop y2 beyond rows"
    );
    const cv::Mat ok_crop = baas::BAASImageUtil::crop(sample, baas::BAASRectangle{0, 0, 4, 3});
    REQUIRE(ok_crop.cols == 4 && ok_crop.rows == 3, "Valid crop must return expected dimensions");
    REQUIRE(ok_crop.at<cv::Vec3b>(0, 0) == cv::Vec3b(10, 20, 200), "Valid crop pixel mismatch");

    // 2. judge_rgb_range() strict bounds & empty/type validation (must return false, never crash).
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(empty_img, {0, 0}, {0, 0, 0}, {255, 255, 255}),
            "judge_rgb_range on empty Mat must return false"
    );
    const cv::Mat gray_img(10, 20, CV_8UC1, cv::Scalar(128));
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(gray_img, {0, 0}, {0, 0, 0}, {255, 255, 255}),
            "judge_rgb_range on non-CV_8UC3 Mat must return false"
    );
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(sample, {-1, 0}, {0, 0, 0}, {255, 255, 255}),
            "judge_rgb_range negative x must return false"
    );
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(sample, {20, 9}, {0, 0, 0}, {255, 255, 255}),
            "judge_rgb_range x == cols must return false"
    );
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(sample, {0, 10}, {0, 0, 0}, {255, 255, 255}),
            "judge_rgb_range y == rows must return false"
    );
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(
                    sample,
                    {1, 1},
                    {0, 0, 0},
                    {255, 255, 255},
                    std::numeric_limits<double>::quiet_NaN()
            ),
            "judge_rgb_range with NaN ratio must return false"
    );
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(sample, {1, 1}, {0, 0, 0}, {255, 255, 255}, -1.0),
            "judge_rgb_range with negative ratio must return false"
    );
    // Border checkAround must clamp safely without crashing and find the corner pixel.
    REQUIRE(
            baas::BAASImageUtil::judge_rgb_range(sample, {0, 0}, {195, 15, 5}, {205, 25, 15}, true, 2),
            "judge_rgb_range checkAround at top-left border must clamp and match"
    );
    REQUIRE(
            baas::BAASImageUtil::judge_rgb_range(sample, {19, 9}, {45, 145, 245}, {55, 155, 255}, true, 3),
            "judge_rgb_range checkAround at bottom-right border must clamp and match"
    );
    REQUIRE(
            baas::BAASImageUtil::judge_rgb_range(sample, {0, 0}, {195, 15, 5}, {205, 25, 15}, true, -1),
            "judge_rgb_range with negative aroundRange must clamp to 0 and test center pixel"
    );
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(sample, {100, 100}, {0, 0, 0}, {255, 255, 255}, true, 2),
            "judge_rgb_range checkAround completely outside image must return false"
    );

    // 3. Mean helpers safe on empty / invalid regions.
    REQUIRE(
            baas::BAASImageUtil::get_mean_rgb(empty_img) == cv::Vec3b(0, 0, 0),
            "get_mean_rgb on empty Mat must return zero"
    );
    REQUIRE(
            baas::BAASImageUtil::get_region_not_black_mean_rgb(empty_img) == cv::Vec3b(0, 0, 0),
            "get_region_not_black_mean_rgb on empty Mat must return zero"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { (void)baas::BAASImageUtil::get_region_mean_rgb(sample, cv::Rect(15, 0, 10, 5)); },
            "get_region_mean_rgb out-of-bounds rect"
    );

    // 4. Signed int overflow rejection in get_region_mean_rgb(cv::Rect).
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() {
                (void)baas::BAASImageUtil::get_region_mean_rgb(
                        sample,
                        cv::Rect(10, 0, (std::numeric_limits<int>::max)(), 5)
                );
            },
            "get_region_mean_rgb INT_MAX width overflow"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() {
                (void)baas::BAASImageUtil::get_region_mean_rgb(
                        sample,
                        cv::Rect(-100, 0, (std::numeric_limits<int>::min)(), 5)
                );
            },
            "get_region_mean_rgb INT_MIN width underflow"
    );

    // 5. CV_8UC1 grayscale, CV_16UC3 / CV_32FC3 clamping, and CV_8UC4 alpha handling.
    REQUIRE(
            baas::BAASImageUtil::get_mean_rgb(gray_img) == cv::Vec3b(128, 128, 128),
            "get_mean_rgb on CV_8UC1 must return {v, v, v}"
    );
    const cv::Mat u16_img(4, 4, CV_16UC3, cv::Scalar(1000, 50, 65535));
    REQUIRE(
            baas::BAASImageUtil::get_mean_rgb(u16_img) == cv::Vec3b(255, 50, 255),
            "get_mean_rgb on CV_16UC3 must clamp channels to [0, 255]"
    );
    REQUIRE(
            baas::BAASImageUtil::get_region_not_black_mean_rgb(u16_img) == cv::Vec3b(255, 50, 255),
            "get_region_not_black_mean_rgb on CV_16UC3 must clamp channels to [0, 255]"
    );
    const cv::Mat f32_img(4, 4, CV_32FC3, cv::Scalar(-10.0f, 123.0f, 500.0f));
    REQUIRE(
            baas::BAASImageUtil::get_mean_rgb(f32_img) == cv::Vec3b(255, 123, 0),
            "get_mean_rgb on CV_32FC3 must clamp negative and >255 channels to [0, 255]"
    );
    REQUIRE(
            baas::BAASImageUtil::get_region_not_black_mean_rgb(f32_img) == cv::Vec3b(255, 123, 0),
            "get_region_not_black_mean_rgb on CV_32FC3 must clamp channels to [0, 255]"
    );

    cv::Mat bgra_img(2, 2, CV_8UC4, cv::Scalar(0, 0, 0, 255));
    bgra_img.at<cv::Vec4b>(0, 1) = cv::Vec4b(30, 60, 90, 255); // RGB=(90, 60, 30), A=255
    cv::Mat bgra_mask;
    baas::BAASImageUtil::gen_not_black_region_mask(bgra_img, bgra_mask);
    REQUIRE(
            bgra_mask.at<unsigned char>(0, 0) == 0 && bgra_mask.at<unsigned char>(0, 1) == 255,
            "gen_not_black_region_mask on CV_8UC4 must treat opaque black as black and keep non-black"
    );
    cv::Mat bgra_filtered = bgra_img.clone();
    baas::BAASImageUtil::filter_rgb(bgra_filtered, cv::Scalar(80, 50, 20), cv::Scalar(100, 70, 40));
    REQUIRE(
            bgra_filtered.at<cv::Vec4b>(0, 1) == cv::Vec4b(30, 60, 90, 255) &&
            bgra_filtered.at<cv::Vec4b>(0, 0) == cv::Vec4b(0, 0, 0, 0),
            "filter_rgb on CV_8UC4 must filter BGR channels regardless of alpha"
    );

    // 6. resize() rejects 3D Mats, unsupported depths (CV_8S), and oversized target dimensions with ValueError.
    cv::Mat resized;
    const int dims_3d[3] = {2, 2, 2};
    const cv::Mat mat_3d(3, dims_3d, CV_8UC1, cv::Scalar(1));
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { baas::BAASImageUtil::resize(mat_3d, resized, 4, 4); },
            "resize on 3D Mat must throw ValueError"
    );
    const cv::Mat mat_s8(4, 4, CV_8SC3, cv::Scalar(1, 2, 3));
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { baas::BAASImageUtil::resize(mat_s8, resized, 8, 8); },
            "resize on CV_8S Mat must throw ValueError"
    );
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { baas::BAASImageUtil::resize(sample, resized, 100000, 100000); },
            "resize with huge dimensions must throw ValueError"
    );
    baas::BAASImageUtil::resize(sample, resized, 40, 20);
    REQUIRE(resized.cols == 40 && resized.rows == 20, "Valid resize must produce expected dimensions");

    // 7. judge_rgb_range(..., checkAround=true) row-major scan parity vs reference brute-force check.
    cv::Mat grid(32, 48, CV_8UC3, cv::Scalar(20, 40, 60)); // RGB=(60, 40, 20)
    grid.at<cv::Vec3b>(13, 17) = cv::Vec3b(12, 200, 240); // RGB=(240, 200, 12)
    grid.at<cv::Vec3b>(31, 47) = cv::Vec3b(90, 180, 15);  // RGB=(15, 180, 90)
    const auto ref_around = [](const cv::Mat& img, baas::BAASPoint pos, cv::Vec3b lo, cv::Vec3b hi, int r) {
        const int radius = (std::max)(0, r);
        for (int y = (std::max)(0, pos.y - radius); y <= (std::min)(img.rows - 1, pos.y + radius); ++y) {
            for (int x = (std::max)(0, pos.x - radius); x <= (std::min)(img.cols - 1, pos.x + radius); ++x) {
                if (baas::BAASImageUtil::judge_rgb_range(img, {x, y}, lo, hi)) {
                    return true;
                }
            }
        }
        return false;
    };
    const std::vector<baas::BAASPoint> probe_pts = {
            {17, 13}, {15, 11}, {19, 15}, {14, 13}, {47, 31}, {45, 29}, {0, 0}, {46, 30}
    };
    const std::vector<int> radii = {-1, 0, 1, 2, 3, 5};
    for (const auto& pt : probe_pts) {
        for (int r : radii) {
            const bool got1 = baas::BAASImageUtil::judge_rgb_range(grid, pt, {235, 195, 10}, {245, 205, 15}, true, r);
            const bool exp1 = ref_around(grid, pt, {235, 195, 10}, {245, 205, 15}, r);
            REQUIRE(got1 == exp1, "judge_rgb_range checkAround row-major parity mismatch (target 1)");

            const bool got2 = baas::BAASImageUtil::judge_rgb_range(grid, pt, {10, 175, 85}, {20, 185, 95}, true, r);
            const bool exp2 = ref_around(grid, pt, {10, 175, 85}, {20, 185, 95}, r);
            REQUIRE(got2 == exp2, "judge_rgb_range checkAround row-major parity mismatch (target 2)");
        }
    }
    REQUIRE(
            !baas::BAASImageUtil::judge_rgb_range(grid, {17, 13}, {250, 195, 10}, {240, 205, 15}, true, 2),
            "judge_rgb_range checkAround with inverted min > max must return false"
    );
}

void test_stage3_config_static_and_gameserver_hardening()
{
    ScopedTempDir temp_dir("stage3_config_hardening");

    // 1. RFC 6901 BAASConfig::remove(): ~0 / ~1 / ~01 unescaping, plain keys with '/', and strict array indices.
    baas::BAASConfig cfg(nlohmann::json{
        {"a/b", 1},
        {"a~b", 2},
        {"a~1b", 3},
        {"foo/bar", 4},
        {"arr", {10, 20, 30}},
        {"nested", {{"keep", true}}}
    });
    cfg.remove("/a~01b");
    REQUIRE(!cfg.contains("/a~01b") && cfg.contains("/a~1b"), "RFC 6901 ~01 must unescape to ~1, not /");
    cfg.remove("/a~1b");
    REQUIRE(!cfg.contains("/a~1b"), "RFC 6901 ~1 must remove key containing '/'");
    cfg.remove("/a~0b");
    REQUIRE(!cfg.contains("/a~0b"), "RFC 6901 ~0 must remove key containing '~'");
    cfg.remove("foo/bar");
    REQUIRE(!cfg.contains("foo/bar"), "Plain key with '/' (no leading '/') must remove top-level key");

    for (const std::string& bad_idx : {
            std::string("/arr/00"),
            std::string("/arr/01"),
            std::string("/arr/-"),
            std::string("/arr/99"),
            std::string("/arr/-1"),
            std::string("/arr/+0"),
            std::string("/arr/0 ")
    }) {
        REQUIRE_THROWS(
                baas::KeyError,
                [&]() { cfg.remove(bad_idx); },
                "RFC 6901 invalid array index remove: " + bad_idx
        );
    }
    REQUIRE(cfg.get_array_size("arr") == 3, "Failed array removes must leave array intact");
    cfg.remove("/arr/0");
    REQUIRE(cfg.get_array_size("arr") == 2 && cfg.getInt("/arr/0") == 20, "Valid /arr/0 remove must erase element 0");

    // 2. Unicode UTF-8 path round-trip via BAASConfig(std::string) + save() + UTF-8 exception messages.
    const std::string unicode_dir_utf8 = "unicode_\xE6\xB5\x8B\xE8\xAF\x95_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    const std::string unicode_file_utf8 = "cfg_\xE6\xB5\x8B\xE8\xAF\x95.json";
    const std::filesystem::path unicode_dir = temp_dir.path() / baas::BAASTextUtil::utf8_to_path(unicode_dir_utf8);
    std::filesystem::create_directories(unicode_dir);
    const std::filesystem::path unicode_path = unicode_dir / baas::BAASTextUtil::utf8_to_path(unicode_file_utf8);
    {
        std::ofstream out(unicode_path, std::ios::binary | std::ios::trunc);
        out << nlohmann::json{{"count", 7}, {"label", "ok"}}.dump(2);
    }
    const std::string unicode_path_utf8 = baas::BAASTextUtil::path_to_utf8(unicode_path);
    baas::BAASConfig unicode_cfg(unicode_path_utf8);
    REQUIRE(unicode_cfg.getInt("count") == 7, "BAASConfig(std::string) must load UTF-8 Unicode path");
    unicode_cfg.replace("count", 42);
    unicode_cfg.save();
    baas::BAASConfig reloaded_unicode(unicode_path_utf8);
    REQUIRE(reloaded_unicode.getInt("count") == 42, "BAASConfig::save() must persist UTF-8 Unicode path");

    bool key_err_has_utf8 = false;
    try {
        (void)reloaded_unicode.get<int>("no_such_key");
    } catch (const baas::KeyError& ex) {
        key_err_has_utf8 = std::string(ex.what()).find(unicode_file_utf8) != std::string::npos;
    }
    REQUIRE(key_err_has_utf8, "KeyError::what() must preserve UTF-8 path");

    bool type_err_has_utf8 = false;
    try {
        (void)reloaded_unicode.get<int>("label");
    } catch (const baas::TypeError& ex) {
        type_err_has_utf8 = std::string(ex.what()).find(unicode_file_utf8) != std::string::npos;
    }
    REQUIRE(type_err_has_utf8, "TypeError::what() must preserve UTF-8 path");

    // 3. BAASUserConfig::update_name() must throw ValueError on non-string rename target (not Release-stripped assert).
    baas::BAASUserConfig user_cfg(nlohmann::json{{"old_key", "val"}});
    baas::BAASConfig bad_rename_map(nlohmann::json{{"old_key", 12345}});
    REQUIRE_THROWS(
            baas::ValueError,
            [&]() { user_cfg.update_name(bad_rename_map); },
            "BAASUserConfig::update_name with non-string target must throw ValueError"
    );

    // 4. 8-thread concurrent BAASStaticConfig::get_shared() + reset() hammer & GameServer::reset().
    const std::filesystem::path res_dir = temp_dir.path() / "resource";
    std::filesystem::create_directories(res_dir);
    {
        std::ofstream out(res_dir / "static.json", std::ios::binary | std::ios::trunc);
        out << nlohmann::json{
            {"servers", {"CN", "JP", "Global"}},
            {"package2server", {
                {"com.RoStar.BlueArchive", "CN"},
                {"com.YostarJP.BlueArchive", "JP"}
            }},
            {"adb_binary_dirs", {"adb_a", "adb_b"}},
            {"valid_packages", {"com.RoStar.BlueArchive", "com.YostarJP.BlueArchive"}}
        }.dump(2);
    }

    const auto prev_paths = baas::runtime_paths();
    struct StaticConfigGuard {
        baas::RuntimePaths saved_paths;
        ~StaticConfigGuard() noexcept
        {
            baas::GameServer::reset();
            baas::BAASStaticConfig::reset();
            baas::apply_runtime_paths(saved_paths);
        }
    };
    const StaticConfigGuard static_guard{prev_paths};

    baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(temp_dir.path()));
    baas::BAASStaticConfig::reset();
    baas::GameServer::reset();

    REQUIRE_THROWS(
            baas::RuntimeError,
            []() { baas::GameServer::init(); },
            "GameServer::init must throw RuntimeError when BAASStaticConfig is not initialized"
    );

    {
        const auto init_cfg = baas::BAASStaticConfig::get_shared();
        REQUIRE(init_cfg != nullptr, "BAASStaticConfig::get_shared() must return valid instance");
        baas::GameServer::init();
        REQUIRE(
                baas::GameServer::valid_servers().size() == 3 &&
                baas::GameServer::package2server("com.YostarJP.BlueArchive") == "JP",
                "GameServer::init() must load servers and package2server from BAASStaticConfig"
        );
        baas::GameServer::reset();
        REQUIRE(
                baas::GameServer::valid_servers().empty() &&
                baas::GameServer::package2server("com.YostarJP.BlueArchive") == "CN",
                "GameServer::reset() must clear cached server tables"
        );
    }

    std::atomic<bool> hammer_ok{true};
    std::vector<std::thread> threads;
    threads.reserve(8);
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&]() {
            for (int iter = 0; iter < 250 && hammer_ok.load(std::memory_order_relaxed); ++iter) {
                try {
                    const auto snap = baas::BAASStaticConfig::get_shared();
                    if (!snap || snap->adb_binary_dirs().size() != 2 || snap->valid_packages().size() != 2) {
                        hammer_ok.store(false, std::memory_order_relaxed);
                        return;
                    }
                    try {
                        baas::GameServer::init();
                    } catch (const baas::RuntimeError&) {
                        // Expected if a concurrent reset() cleared staticConfig right before GameServer::init().
                    }
                    (void)baas::GameServer::valid_servers();
                    (void)baas::GameServer::package2server("com.YostarJP.BlueArchive");
                } catch (...) {
                    hammer_ok.store(false, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&]() {
            for (int iter = 0; iter < 250 && hammer_ok.load(std::memory_order_relaxed); ++iter) {
                baas::BAASStaticConfig::reset();
                baas::GameServer::reset();
                std::this_thread::yield();
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    REQUIRE(hammer_ok.load(), "8-thread concurrent BAASStaticConfig::get_shared() + reset() hammer must not UAF");
}

} // namespace

int main()
{
    try {
        test_exception_hierarchy_and_message_lifetime();
        test_logger_null_and_stderr_modes_create_no_output_dir();
        test_baas_config_remove_replace_types_and_parse_errors();
        test_concurrent_config_update();
        test_stage3_config_static_and_gameserver_hardening();
        test_thread_pool_rapid_submit_and_shutdown();
        test_external_ipc_shm_roundtrip_and_error_safety();
        test_external_ipc_raii_no_truncate_and_pinning();
        test_image_resource_concurrency_non_poisoning_and_clear();
        test_chrono_util_monotonic_and_y2038();
        test_image_util_bounds_validation();
        baas::BAASLogSystem::shutdown();
        std::cout << "InfraAndConfigTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        baas::BAASLogSystem::shutdown();
        std::cerr << "InfraAndConfigTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
