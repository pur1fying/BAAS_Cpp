#include "host/BAASRuntimeInstanceLock.h"

#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "BAASExceptions.h"
#include "HostOsUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::string sanitize_role_filename(const std::string& role)
{
    std::string clean;
    clean.reserve(role.size());
    for (const char ch : role) {
        const unsigned char uch = static_cast<unsigned char>(ch);
        clean.push_back((std::isalnum(uch) || ch == '_' || ch == '-') ? ch : '_');
    }
    return clean.empty() ? std::string("instance") : clean;
}

std::string read_json_string_field(const nlohmann::json& obj, const char* key)
{
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get_ref<const std::string&>() : std::string{};
}

#ifdef _WIN32
void ensure_directory_fast(const std::filesystem::path& dir, host_os::OwnerOnlySecurity& sec)
{
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            throw RuntimeError("Invalid runtime lock directory (not a real directory)");
        }
        return;
    }
    std::filesystem::path cur = dir.root_path();
    for (const auto& comp : dir.relative_path()) {
        if (comp == L"." || comp == L"..") {
            throw RuntimeError("Invalid relative segment in runtime lock directory");
        }
        cur /= comp;
        const DWORD c_attrs = GetFileAttributesW(cur.c_str());
        if (c_attrs != INVALID_FILE_ATTRIBUTES) {
            if ((c_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
                (c_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                throw RuntimeError("Invalid runtime lock ancestor directory");
            }
            continue;
        }
        if (!CreateDirectoryW(cur.c_str(), &sec.attributes) && GetLastError() != ERROR_ALREADY_EXISTS) {
            throw RuntimeError("Failed to create runtime lock directory");
        }
    }
}

bool read_existing_file_pinned(const std::filesystem::path& file, std::size_t max_bytes, std::string& out)
{
    const HANDLE raw = CreateFileW(
            file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return false;
        }
        throw RuntimeError("Unable to open existing runtime file for role verification");
    }
    const host_os::ScopedHandle guard = host_os::adopt_win_handle(raw);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        throw RuntimeError("Invalid runtime file path (reparse point or directory)");
    }
    const std::uint64_t fsize = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32U) | info.nFileSizeLow;
    if (fsize == 0) {
        out.clear();
        return true;
    }
    if (fsize > max_bytes) {
        throw RuntimeError("Existing runtime file exceeds size limit");
    }
    out.resize(static_cast<std::size_t>(fsize));
    std::size_t total = 0;
    while (total < out.size()) {
        DWORD got = 0;
        if (!ReadFile(raw, out.data() + total, static_cast<DWORD>(out.size() - total), &got, nullptr)) {
            throw RuntimeError("Unable to read existing runtime file");
        }
        if (got == 0) {
            break;
        }
        total += static_cast<std::size_t>(got);
    }
    out.resize(total);
    return true;
}
#else
void ensure_directory_fast(const std::filesystem::path& dir)
{
    struct stat st{};
    if (::lstat(dir.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            throw RuntimeError("Invalid runtime lock directory (symlink or non-directory)");
        }
        return;
    }
    std::filesystem::path cur = dir.root_path();
    for (const auto& comp : dir.relative_path()) {
        if (comp == "." || comp == "..") {
            throw RuntimeError("Invalid relative segment in runtime lock directory");
        }
        cur /= comp;
        struct stat cst{};
        if (::lstat(cur.c_str(), &cst) == 0) {
            if (S_ISLNK(cst.st_mode) || !S_ISDIR(cst.st_mode)) {
                throw RuntimeError("Invalid runtime lock ancestor directory");
            }
            continue;
        }
        if (::mkdir(cur.c_str(), 0700) == 0) {
            (void)::chmod(cur.c_str(), 0700);
        } else if (errno != EEXIST) {
            throw RuntimeError("Failed to create runtime lock directory");
        }
    }
}

bool read_existing_file_pinned(const std::filesystem::path& file, std::size_t max_bytes, std::string& out)
{
    const host_os::ScopedFd fd(::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd.valid()) {
        if (errno == ENOENT) {
            return false;
        }
        throw RuntimeError(errno == ELOOP ? "Invalid runtime file path (symlink rejected)"
                                          : "Unable to open existing runtime file for role verification");
    }
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
        throw RuntimeError("Invalid runtime file path (non-regular file)");
    }
    if (st.st_size == 0) {
        out.clear();
        return true;
    }
    if (static_cast<std::uint64_t>(st.st_size) > max_bytes) {
        throw RuntimeError("Existing runtime file exceeds size limit");
    }
    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t total = 0;
    while (total < out.size()) {
        const ssize_t got = ::read(fd.get(), out.data() + total, out.size() - total);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw RuntimeError("Unable to read existing runtime file");
        }
        if (got == 0) {
            break;
        }
        total += static_cast<std::size_t>(got);
    }
    out.resize(total);
    return true;
}
#endif

void validate_existing_runtime_file(const std::filesystem::path& file, const BAASRuntimeLockOptions& options)
{
    std::string raw;
    if (!read_existing_file_pinned(file, options.max_existing_file_bytes, raw) || raw.empty()) {
        return;
    }
    nlohmann::json existing;
    try {
        existing = nlohmann::json::parse(raw);
    } catch (const nlohmann::json::exception& err) {
        throw RuntimeError(std::string("Refusing to overwrite non-JSON runtime file: ") + err.what());
    }
    if (!existing.is_object()) {
        throw RuntimeError("Refusing to overwrite non-object runtime file");
    }
    const std::string actual_role = read_json_string_field(existing, "role");
    if (!options.expected_role.empty()) {
        if (actual_role != options.expected_role) {
            throw RuntimeError("Refusing to overwrite runtime file belonging to role '" +
                               actual_role + "' (expected '" + options.expected_role + "')");
        }
    } else if (actual_role.empty()) {
        throw RuntimeError("Refusing to overwrite runtime file without role metadata");
    }
    if (!options.expected_event.empty()) {
        const std::string actual_event = read_json_string_field(existing, "event");
        if (actual_event != options.expected_event) {
            throw RuntimeError("Refusing to overwrite runtime file with unexpected event '" +
                               actual_event + "'");
        }
    }
}

} // namespace

std::string baas_random_ipc_token()
{
    std::array<unsigned char, 32> bytes{};
    if (!host_os::read_random_bytes(bytes.data(), bytes.size())) {
        throw RuntimeError("System cryptographic RNG unavailable");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2U);
    for (const unsigned char byte : bytes) {
        token.push_back(kHex[byte >> 4U]);
        token.push_back(kHex[byte & 0x0FU]);
    }
    return token;
}

std::filesystem::path baas_private_runtime_root()
{
#ifdef _WIN32
    wchar_t* raw_base = nullptr;
    std::size_t len = 0;
    if (_wdupenv_s(&raw_base, &len, L"LOCALAPPDATA") != 0 || raw_base == nullptr) {
        throw RuntimeError("LOCALAPPDATA environment variable is unavailable");
    }
    std::filesystem::path base(raw_base);
    std::free(raw_base);
#else
    const char* raw_base = std::getenv("HOME");
    if (raw_base == nullptr) {
        throw RuntimeError("HOME environment variable is unavailable");
    }
    std::filesystem::path base(raw_base);
#endif
    if (base.empty() || !base.is_absolute()) {
        throw RuntimeError("Private runtime root base directory must be absolute");
    }
    return base / ".baas" / "runtime";
}

std::filesystem::path baas_runtime_lock_path(
        const std::filesystem::path& scope_path,
        const std::string& role,
        const std::filesystem::path& runtime_root
)
{
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::weakly_canonical(scope_path, ec);
    if (ec || resolved.empty()) {
        ec.clear();
        resolved = std::filesystem::absolute(scope_path, ec).lexically_normal();
    }
    const std::string key = BAASTextUtil::sha256_hex(BAASTextUtil::path_to_utf8(resolved));
    const std::filesystem::path root = runtime_root.empty() ? baas_private_runtime_root() : runtime_root;
    return root / key / (sanitize_role_filename(role) + ".runtime.json");
}

struct BAASRuntimeInstanceLock::Impl {
#ifdef _WIN32
    host_os::ScopedHandle handle;
    host_os::OwnerOnlySecurity security;
    void close() noexcept { handle.reset(); }
    [[nodiscard]] bool valid() const noexcept { return host_os::is_valid_win_handle(handle.get()); }
#else
    host_os::ScopedFd fd;
    void close() noexcept { fd.reset(); }
    [[nodiscard]] bool valid() const noexcept { return fd.valid(); }
#endif
};

BAASRuntimeInstanceLock::BAASRuntimeInstanceLock(
        const std::filesystem::path& file,
        BAASRuntimeLockOptions options
)
    : impl_(std::make_unique<Impl>()),
      file_(std::filesystem::absolute(file).lexically_normal()),
      options_(std::move(options))
{
    const std::filesystem::path directory = file_.parent_path();
    if (directory.empty()) {
        throw ValueError("Runtime instance lock path must have a parent directory");
    }
    lock_file_ = file_;
    lock_file_ += ".lock";

#ifdef _WIN32
    if (!impl_->security.initialize()) {
        throw RuntimeError("Failed to initialize owner-only security descriptor for lock file");
    }
    ensure_directory_fast(directory, impl_->security);
    // dwShareMode = 0 enforces exclusive lock AND blocks rename/delete bypasses (no LockFileEx).
    const HANDLE raw = CreateFileW(
            lock_file_.c_str(), GENERIC_READ | GENERIC_WRITE | READ_CONTROL, 0,
            &impl_->security.attributes, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        throw RuntimeError(GetLastError() == ERROR_SHARING_VIOLATION
                                   ? "Runtime instance lock is already held by another process"
                                   : "Failed to open runtime instance lock file");
    }
    impl_->handle = host_os::adopt_win_handle(raw);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        impl_->close();
        throw RuntimeError("Lock file is a reparse point or directory");
    }
    if (!impl_->security.is_private(raw)) {
        impl_->close();
        throw RuntimeError("Runtime instance lock file does not have owner-only permissions");
    }
#else
    ensure_directory_fast(directory);
    for (int attempt = 0; attempt < 4; ++attempt) {
        host_os::ScopedFd cand(::open(lock_file_.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!cand.valid()) {
            throw RuntimeError("Failed to open runtime instance lock file");
        }
        struct stat fst{};
        if (::fstat(cand.get(), &fst) != 0 || !S_ISREG(fst.st_mode)) {
            throw RuntimeError("Lock file is not a regular file");
        }
        if ((fst.st_mode & 077) != 0 || fst.st_uid != ::geteuid()) {
            throw RuntimeError("Runtime instance lock file does not have owner-only permissions");
        }
        if (::flock(cand.get(), LOCK_EX | LOCK_NB) != 0) {
            throw RuntimeError("Runtime instance lock is already held by another process");
        }
        struct stat pst{};
        if (::lstat(lock_file_.c_str(), &pst) == 0 &&
            pst.st_dev == fst.st_dev && pst.st_ino == fst.st_ino) {
            impl_->fd = std::move(cand);
            break;
        }
    }
    if (!impl_->valid()) {
        throw RuntimeError("Failed to verify runtime instance lock inode after flock");
    }
#endif

    try {
        validate_existing_runtime_file(file_, options_);
    } catch (...) {
        impl_->close();
        throw;
    }
}

BAASRuntimeInstanceLock::~BAASRuntimeInstanceLock() noexcept { release(); }

bool BAASRuntimeInstanceLock::is_locked() const noexcept { return impl_ && impl_->valid(); }

void BAASRuntimeInstanceLock::release() noexcept
{
    if (has_published_) {
        try {
            std::string actual;
            if (read_existing_file_pinned(file_, published_.size() + 1U, actual) && actual == published_) {
                std::error_code ec;
                std::filesystem::remove(file_, ec);
            }
        } catch (...) {
        }
        published_.clear();
        has_published_ = false;
    }
    if (impl_) {
        impl_->close();
    }
}

void BAASRuntimeInstanceLock::publish(const std::string& data)
{
    if (!is_locked()) {
        throw RuntimeError("Cannot publish without holding runtime instance lock");
    }
    std::filesystem::path temp = file_;
    temp += "." + baas_random_ipc_token().substr(0, 16);
    bool written = false;

#ifdef _WIN32
    const HANDLE raw = CreateFileW(
            temp.c_str(), GENERIC_WRITE, FILE_SHARE_DELETE, &impl_->security.attributes,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        throw RuntimeError("Failed to create temporary runtime metadata file");
    }
    {
        const host_os::ScopedHandle guard = host_os::adopt_win_handle(raw);
        written = host_os::write_all_win_handle(raw, data.data(), data.size()) &&
                  (FlushFileBuffers(raw) != 0);
    }
    if (written) {
        written = false;
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (MoveFileExW(temp.c_str(), file_.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
                written = true;
                break;
            }
            const DWORD err = GetLastError();
            if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
#else
    {
        const host_os::ScopedFd fd(::open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!fd.valid()) {
            throw RuntimeError("Failed to create temporary runtime metadata file");
        }
        written = host_os::write_all_fd(fd.get(), data.data(), data.size()) && (::fsync(fd.get()) == 0);
    }
    std::error_code ec;
    if (written) {
        std::filesystem::rename(temp, file_, ec);
        written = !ec;
    }
#endif
    if (!written) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        throw RuntimeError("Failed to publish runtime metadata file");
    }
    published_ = data;
    has_published_ = true;
}

void BAASRuntimeInstanceLock::publish_json(const nlohmann::json& record)
{
    publish(record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

BAAS_NAMESPACE_END
