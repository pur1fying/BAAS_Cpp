#include "config/BAASConfig.h"
#include "config/BAASGlobalSetting.h"
#include "config/BAASStaticConfig.h"
#include "config/BAASUserConfig.h"

#if defined(OPENCV_ALL_HPP) || defined(OPENCV_CORE_HPP) || defined(CV_VERSION)
#error "BAASConfig headers must not transitively include OpenCV!"
#endif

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
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "BAASExceptions.h"
#include "BAASExternalIPC.h"
#include "BAASGlobals.h"
#include "BAASLogger.h"
#include "RuntimePaths.h"
#include "ThreadPool.h"
#include "utils/BAASRandomUtil.h"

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
    baas::BAASLogger::set_global_mode(baas::LoggerMode::NULL_SINK);

    baas::BAASLogger* global_log = baas::GlobalLogger::getGlobalLogger();
    REQUIRE(global_log != nullptr, "getGlobalLogger must return non-null logger");
    REQUIRE(global_log == baas::BAASGlobalLogger, "BAASGlobalLogger must alias unified BAASLogger");
    REQUIRE(global_log->mode() == baas::LoggerMode::NULL_SINK, "Global logger mode must be NULL_SINK");

    global_log->BAASInfo("suppressed info");
    global_log->BAASWarn("suppressed warn");
    global_log->BAASError("suppressed error");
    global_log->hr(std::string(120, 'X'));
    global_log->sub_title("unit_test_subtitle");
    global_log->Path(temp_dir.path());

    baas::BAASLogger* sub_log = baas::BAASLogger::get("profile_alpha");
    REQUIRE(sub_log != nullptr, "Named logger must be non-null");
    sub_log->BAASInfo("named suppressed info");

    baas::BAASLogger stderr_log(baas::LoggerMode::STDERR_ONLY, "stderr_probe");
    stderr_log.set_enable(0b00);
    stderr_log.BAASInfo("muted stderr probe");

    REQUIRE(
            !std::filesystem::exists(temp_dir.path() / "output"),
            "NULL_SINK and STDERR_ONLY modes must never create ./output directory"
    );
}

void test_baas_config_remove_replace_types_and_parse_errors()
{
    ScopedTempDir temp_dir("baas_config_test");
    baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(temp_dir.path()));
    baas::BAASLogger::set_global_mode(baas::LoggerMode::NULL_SINK);
    baas::GlobalLogger::getGlobalLogger();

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
    baas::BAASConfig cfg(initial, baas::BAASGlobalLogger);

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
                baas::BAASConfig broken(broken_file, baas::BAASGlobalLogger, false);
                (void)broken;
            },
            "malformed JSON file parse"
    );
}

void test_concurrent_config_update()
{
    baas::BAASLogger::set_global_mode(baas::LoggerMode::NULL_SINK);
    baas::GlobalLogger::getGlobalLogger();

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

    const baas::BAASUserConfig shared_template(template_json, baas::BAASGlobalLogger);
    const baas::BAASConfig shared_renames(rename_json, baas::BAASGlobalLogger);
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
                    baas::BAASUserConfig user_cfg(user_json, baas::BAASGlobalLogger);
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
    // Uninitialized pool destruction must not block or crash.
    {
        baas::ThreadPool idle_pool(3);
    }

    for (int round = 0; round < 40; ++round) {
        baas::ThreadPool pool(4);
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

        for (int i = 0; i < kTaskCount; ++i) {
            REQUIRE(
                    futures[static_cast<std::size_t>(i)].get() == i * 3 + round,
                    "Every queued ThreadPool task must complete before shutdown finishes"
            );
        }
    }

    // Idle workers must release captured shared_ptr objects immediately upon task completion
    // (both normal return and exception) without waiting for subsequent tasks or pool shutdown.
    {
        baas::ThreadPool pool(4);
        pool.init();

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

} // namespace

int main()
{
    try {
        test_exception_hierarchy_and_message_lifetime();
        test_logger_null_and_stderr_modes_create_no_output_dir();
        test_baas_config_remove_replace_types_and_parse_errors();
        test_concurrent_config_update();
        test_thread_pool_rapid_submit_and_shutdown();
        test_external_ipc_shm_roundtrip_and_error_safety();
        baas::BAASLogger::shutdown_all();
        std::cout << "InfraAndConfigTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        baas::BAASLogger::shutdown_all();
        std::cerr << "InfraAndConfigTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
