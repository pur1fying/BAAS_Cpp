#include "host/BAASRuntimeInstanceLock.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "BAASExceptions.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

#ifdef _WIN32
using ScopedWinHandle = std::unique_ptr<void, decltype(&CloseHandle)>;

struct OwnerOnlySecurity {
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
    alignas(ACL) std::array<std::byte, sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE> acl{};
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};

    bool initialize() noexcept
    {
        HANDLE raw_token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
            return false;
        }
        const ScopedWinHandle token(raw_token, CloseHandle);
        DWORD size = 0;
        if (!GetTokenInformation(
                    token.get(),
                    TokenUser,
                    user.data(),
                    static_cast<DWORD>(user.size()),
                    &size
            )) {
            return false;
        }
        const auto sid = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
        const auto dacl = reinterpret_cast<PACL>(acl.data());
        return InitializeAcl(dacl, static_cast<DWORD>(acl.size()), ACL_REVISION) &&
               AddAccessAllowedAce(dacl, ACL_REVISION, FILE_ALL_ACCESS, sid) &&
               InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) &&
               SetSecurityDescriptorOwner(&descriptor, sid, FALSE) &&
               SetSecurityDescriptorDacl(&descriptor, TRUE, dacl, FALSE) &&
               SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
    }
};

bool is_reparse_point_win(const std::filesystem::path& path) noexcept
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}
#endif

std::string sanitize_role_filename(const std::string& role)
{
    std::string clean;
    clean.reserve(role.size());
    for (const char ch : role) {
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (std::isalnum(uch) || ch == '_' || ch == '-') {
            clean.push_back(ch);
        } else {
            clean.push_back('_');
        }
    }
    return clean.empty() ? std::string("instance") : clean;
}

void validate_existing_runtime_file(
        const std::filesystem::path& file,
        const BAASRuntimeLockOptions& options
)
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(file, ec);
    if (status.type() == std::filesystem::file_type::not_found) {
        return;
    }
    if (ec) {
        throw RuntimeError("Unable to inspect existing runtime file status: " + ec.message());
    }
    if (!std::filesystem::exists(status)) {
        return;
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        throw RuntimeError("Invalid runtime file path (non-regular or symlink)");
    }
#ifdef _WIN32
    if (is_reparse_point_win(file)) {
        throw RuntimeError("Invalid runtime file path (reparse point)");
    }
#endif

    const auto size = std::filesystem::file_size(file, ec);
    if (ec) {
        throw RuntimeError("Unable to inspect existing runtime file");
    }
    // Tolerate 0-byte leftover files left behind by a prior mid-write crash.
    if (size == 0) {
        return;
    }
    if (size > options.max_existing_file_bytes) {
        throw RuntimeError("Existing runtime file exceeds size limit");
    }

    std::ifstream input(file, std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        throw RuntimeError("Unable to open existing runtime file for role verification");
    }
    nlohmann::json existing;
    try {
        existing = nlohmann::json::parse(input);
    } catch (const nlohmann::json::exception& err) {
        throw RuntimeError(
                std::string("Refusing to overwrite non-JSON runtime file: ") + err.what()
        );
    }
    if (!existing.is_object()) {
        throw RuntimeError("Refusing to overwrite non-object runtime file");
    }

    const std::string actual_role = existing.value("role", std::string{});
    if (!options.expected_role.empty()) {
        if (actual_role != options.expected_role) {
            throw RuntimeError(
                    "Refusing to overwrite runtime file belonging to role '" + actual_role +
                    "' (expected '" + options.expected_role + "')"
            );
        }
    } else if (actual_role.empty()) {
        throw RuntimeError("Refusing to overwrite runtime file without role metadata");
    }

    if (!options.expected_event.empty()) {
        const std::string actual_event = existing.value("event", std::string{});
        if (actual_event != options.expected_event) {
            throw RuntimeError(
                    "Refusing to overwrite runtime file with unexpected event '" + actual_event + "'"
            );
        }
    }
}

} // namespace

std::string baas_random_ipc_token()
{
    std::array<unsigned char, 32> bytes{};
#ifdef _WIN32
    if (BCryptGenRandom(
                nullptr,
                bytes.data(),
                static_cast<ULONG>(bytes.size()),
                BCRYPT_USE_SYSTEM_PREFERRED_RNG
        ) != 0) {
        throw RuntimeError("System cryptographic RNG unavailable");
    }
#else
    std::ifstream input("/dev/urandom", std::ios::in | std::ios::binary);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw RuntimeError("System cryptographic RNG unavailable");
    }
#endif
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
    const std::filesystem::path root =
            runtime_root.empty() ? baas_private_runtime_root() : runtime_root;
    return root / key / (sanitize_role_filename(role) + ".runtime.json");
}

struct BAASRuntimeInstanceLock::Impl {
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;

    void close() noexcept
    {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return handle != INVALID_HANDLE_VALUE && handle != nullptr;
    }
#else
    int fd = -1;

    void close() noexcept
    {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return fd >= 0;
    }
#endif

    ~Impl() noexcept
    {
        close();
    }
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
    std::filesystem::create_directories(directory);

    std::error_code ec;
    if (std::filesystem::is_symlink(directory, ec) || std::filesystem::is_symlink(file_, ec)) {
        throw RuntimeError("Invalid runtime lock path (symlink rejected)");
    }
#ifdef _WIN32
    if (is_reparse_point_win(directory) || is_reparse_point_win(file_)) {
        throw RuntimeError("Invalid runtime lock path (reparse point rejected)");
    }
#endif

    lock_file_ = file_;
    lock_file_ += ".lock";

#ifdef _WIN32
    OwnerOnlySecurity security;
    if (!security.initialize()) {
        throw RuntimeError("Failed to initialize owner-only security descriptor for lock file");
    }
    impl_->handle = CreateFileW(
            lock_file_.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            &security.attributes,
            OPEN_ALWAYS,
            FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr
    );
    if (!impl_->valid()) {
        throw RuntimeError("Failed to open runtime instance lock file");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(impl_->handle, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        impl_->close();
        throw RuntimeError("Lock file is a reparse point or directory");
    }
    OVERLAPPED ov{};
    if (!LockFileEx(
                impl_->handle,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                0,
                1,
                0,
                &ov
        )) {
        impl_->close();
        throw RuntimeError("Runtime instance lock is already held by another process");
    }
#else
    impl_->fd = ::open(lock_file_.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (impl_->fd < 0) {
        throw RuntimeError("Failed to open runtime instance lock file");
    }
    struct stat st{};
    if (::fstat(impl_->fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        impl_->close();
        throw RuntimeError("Lock file is not a regular file");
    }
    if (::flock(impl_->fd, LOCK_EX | LOCK_NB) != 0) {
        impl_->close();
        throw RuntimeError("Runtime instance lock is already held by another process");
    }
#endif

    try {
        validate_existing_runtime_file(file_, options_);
    } catch (...) {
        impl_->close();
        throw;
    }
}

BAASRuntimeInstanceLock::~BAASRuntimeInstanceLock() noexcept
{
    release();
}

BAASRuntimeInstanceLock::BAASRuntimeInstanceLock(BAASRuntimeInstanceLock&& other) noexcept
    : impl_(std::move(other.impl_)),
      file_(std::move(other.file_)),
      lock_file_(std::move(other.lock_file_)),
      options_(std::move(other.options_)),
      published_(std::move(other.published_))
{
}

BAASRuntimeInstanceLock& BAASRuntimeInstanceLock::operator=(
        BAASRuntimeInstanceLock&& other
) noexcept
{
    if (this != &other) {
        release();
        impl_ = std::move(other.impl_);
        file_ = std::move(other.file_);
        lock_file_ = std::move(other.lock_file_);
        options_ = std::move(other.options_);
        published_ = std::move(other.published_);
    }
    return *this;
}

bool BAASRuntimeInstanceLock::is_locked() const noexcept
{
    return impl_ && impl_->valid();
}

void BAASRuntimeInstanceLock::release() noexcept
{
    if (!published_.empty()) {
        try {
            std::error_code ec;
            const auto status = std::filesystem::symlink_status(file_, ec);
            bool safe_regular =
                    !ec && std::filesystem::is_regular_file(status) &&
                    !std::filesystem::is_symlink(status);
#ifdef _WIN32
            if (safe_regular && is_reparse_point_win(file_)) {
                safe_regular = false;
            }
#endif
            if (safe_regular && std::filesystem::file_size(file_, ec) == published_.size() && !ec) {
                std::ifstream input(file_, std::ios::in | std::ios::binary);
                std::string actual(published_.size(), '\0');
                if (input.read(actual.data(), static_cast<std::streamsize>(actual.size())) &&
                    actual == published_) {
                    input.close();
                    std::filesystem::remove(file_, ec);
                }
            }
        } catch (...) {
        }
        published_.clear();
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
    OwnerOnlySecurity security;
    if (!security.initialize()) {
        throw RuntimeError("Failed to initialize owner-only security descriptor for runtime file");
    }
    const HANDLE raw = CreateFileW(
            temp.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_DELETE,
            &security.attributes,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr
    );
    if (raw == INVALID_HANDLE_VALUE) {
        throw RuntimeError("Failed to create temporary runtime metadata file");
    }
    {
        const ScopedWinHandle guard(raw, CloseHandle);
        DWORD total = 0;
        written = true;
        while (total < data.size()) {
            const DWORD chunk = static_cast<DWORD>(
                    std::min<std::size_t>(data.size() - total, 65536U)
            );
            DWORD count = 0;
            if (!WriteFile(raw, data.data() + total, chunk, &count, nullptr) || count == 0) {
                written = false;
                break;
            }
            total += count;
        }
        if (written) {
            written = (FlushFileBuffers(raw) != 0);
        }
    }
    if (written) {
        written = (MoveFileExW(
                           temp.c_str(),
                           file_.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
                   ) != 0);
    }
    if (!written) {
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        throw RuntimeError("Failed to publish runtime metadata file");
    }
#else
    const int fd = ::open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw RuntimeError("Failed to create temporary runtime metadata file");
    }
    std::size_t total = 0;
    written = true;
    while (total < data.size()) {
        const ssize_t n = ::write(fd, data.data() + total, data.size() - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            written = false;
            break;
        }
        total += static_cast<std::size_t>(n);
    }
    if (written && ::fsync(fd) != 0) {
        written = false;
    }
    ::close(fd);

    std::error_code ec;
    if (written) {
        std::filesystem::rename(temp, file_, ec);
    }
    if (!written || ec) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        throw RuntimeError("Failed to publish runtime metadata file");
    }
#endif
    published_ = data;
}

void BAASRuntimeInstanceLock::publish_json(const nlohmann::json& record)
{
    publish(record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

BAAS_NAMESPACE_END
