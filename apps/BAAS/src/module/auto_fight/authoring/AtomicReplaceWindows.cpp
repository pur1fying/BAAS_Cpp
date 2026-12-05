#include "module/auto_fight/authoring/AtomicFile.h"

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <system_error>
#include <utility>

#include "module/auto_fight/workflow/AuthoringHash.h"

BAAS_NAMESPACE_BEGIN

namespace {

class ScopedWinHandle {
public:
    explicit ScopedWinHandle(HANDLE h = INVALID_HANDLE_VALUE) noexcept : h_(h)
    {
    }

    ~ScopedWinHandle()
    {
        close();
    }

    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;

    [[nodiscard]] HANDLE get() const noexcept
    {
        return h_;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return h_ != INVALID_HANDLE_VALUE && h_ != nullptr;
    }

    void close() noexcept
    {
        if (valid()) {
            CloseHandle(h_);
            h_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

std::wstring random_hex_token()
{
    std::array<unsigned char, 16> buf{};
    if (BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return L"fallback00000000";
    }
    constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring out(32, L'0');
    for (std::size_t i = 0; i < buf.size(); ++i) {
        out[i * 2] = kHex[buf[i] >> 4u];
        out[i * 2 + 1] = kHex[buf[i] & 0x0fu];
    }
    return out;
}

bool is_regular_non_reparse(HANDLE h) noexcept
{
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info)) {
        return false;
    }
    return (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
           (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

} // namespace

AtomicReadOutcome atomic_read_regular_file(
        const std::filesystem::path& target,
        std::size_t max_bytes
)
{
    ScopedWinHandle h(CreateFileW(
            target.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_ATTRIBUTE_NORMAL,
            nullptr
    ));
    if (!h.valid()) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return {.ok = false, .exists = false, .error_code = "FILE_NOT_FOUND", .message = "Workflow file does not exist."};
        }
        return {.ok = false, .exists = false, .error_code = "FILE_READ_ERROR", .message = "Failed to open workflow file."};
    }

    if (!is_regular_non_reparse(h.get())) {
        return {.ok = false, .exists = true, .error_code = "SYMLINK_ESCAPE_REJECTED", .message = "Target is not a regular non-reparse file."};
    }

    LARGE_INTEGER size_li{};
    if (!GetFileSizeEx(h.get(), &size_li) || size_li.QuadPart < 0) {
        return {.ok = false, .exists = true, .error_code = "FILE_READ_ERROR", .message = "Failed to query file size."};
    }
    if (static_cast<unsigned long long>(size_li.QuadPart) > max_bytes) {
        return {.ok = false, .exists = true, .error_code = "FILE_TOO_LARGE", .message = "Workflow file exceeds 8 MiB limit."};
    }

    std::string content(static_cast<std::size_t>(size_li.QuadPart), '\0');
    std::size_t offset = 0;
    while (offset < content.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(content.size() - offset, 1u << 20u));
        DWORD read_bytes = 0;
        if (!ReadFile(h.get(), content.data() + offset, chunk, &read_bytes, nullptr) || read_bytes == 0) {
            return {.ok = false, .exists = true, .error_code = "FILE_READ_ERROR", .message = "Failed while reading workflow file."};
        }
        offset += read_bytes;
    }

    AtomicReadOutcome out;
    out.ok = true;
    out.exists = true;
    out.sha256 = sha256_hex(content);
    out.bytes = std::move(content);
    return out;
}

AtomicWriteOutcome atomic_write_regular_file(
        const std::filesystem::path& target,
        const std::string& bytes,
        bool allow_overwrite,
        const std::string& expected_existing_sha256
)
{
    if (bytes.size() > MAX_WORKFLOW_FILE_BYTES) {
        return {.ok = false, .error_code = "FILE_TOO_LARGE", .message = "Workflow payload exceeds 8 MiB limit."};
    }

    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) {
            return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed to create parent directory."};
        }
    }

    const DWORD existing_attrs = GetFileAttributesW(target.c_str());
    const bool target_exists = (existing_attrs != INVALID_FILE_ATTRIBUTES);
    if (target_exists) {
        if ((existing_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (existing_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return {.ok = false, .error_code = "SYMLINK_ESCAPE_REJECTED", .message = "Refusing to overwrite directory or reparse point."};
        }
        if (!allow_overwrite) {
            return {.ok = false, .error_code = "OVERWRITE_REQUIRED", .message = "Target file already exists; set overwrite=true explicitly."};
        }
        if (!expected_existing_sha256.empty()) {
            const auto current = atomic_read_regular_file(target);
            if (!current.ok || current.sha256 != expected_existing_sha256) {
                return {.ok = false, .error_code = "REVISION_CONFLICT", .message = "On-disk file SHA-256 changed concurrently."};
            }
        }
    } else if (!expected_existing_sha256.empty()) {
        return {.ok = false, .error_code = "REVISION_CONFLICT", .message = "Expected existing file does not exist."};
    }

    const std::filesystem::path temp_path = target.parent_path() /
            (L"." + target.filename().wstring() + L".baas-tmp-" + random_hex_token());

    {
        ScopedWinHandle tmp(CreateFileW(
                temp_path.c_str(),
                GENERIC_WRITE,
                0,
                nullptr,
                CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL,
                nullptr
        ));
        if (!tmp.valid()) {
            return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed to create temporary sibling file."};
        }

        std::size_t written_total = 0;
        while (written_total < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written_total, 1u << 20u));
            DWORD written = 0;
            if (!WriteFile(tmp.get(), bytes.data() + written_total, chunk, &written, nullptr) || written != chunk) {
                tmp.close();
                DeleteFileW(temp_path.c_str());
                return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed while writing temporary file."};
            }
            written_total += written;
        }
        if (!FlushFileBuffers(tmp.get())) {
            tmp.close();
            DeleteFileW(temp_path.c_str());
            return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed to flush temporary file buffers."};
        }
    }

    DWORD move_flags = MOVEFILE_WRITE_THROUGH;
    if (allow_overwrite) {
        move_flags |= MOVEFILE_REPLACE_EXISTING;
    }
    if (!MoveFileExW(temp_path.c_str(), target.c_str(), move_flags)) {
        const DWORD err = GetLastError();
        DeleteFileW(temp_path.c_str());
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) {
            return {.ok = false, .error_code = "OVERWRITE_REQUIRED", .message = "Target file already exists."};
        }
        return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Atomic MoveFileExW failed."};
    }

    return {.ok = true, .sha256 = sha256_hex(bytes)};
}

AtomicWriteOutcome atomic_rename_regular_file(
        const std::filesystem::path& source,
        const std::filesystem::path& target,
        bool allow_overwrite
)
{
    const auto src_read = atomic_read_regular_file(source);
    if (!src_read.ok) {
        return {.ok = false, .error_code = src_read.error_code, .message = src_read.message};
    }
    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    const DWORD dst_attrs = GetFileAttributesW(target.c_str());
    if (dst_attrs != INVALID_FILE_ATTRIBUTES) {
        if ((dst_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || (dst_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return {.ok = false, .error_code = "SYMLINK_ESCAPE_REJECTED", .message = "Destination is a directory or reparse point."};
        }
        if (!allow_overwrite) {
            return {.ok = false, .error_code = "OVERWRITE_REQUIRED", .message = "Destination already exists; set overwrite=true explicitly."};
        }
    }
    DWORD flags = MOVEFILE_WRITE_THROUGH | (allow_overwrite ? MOVEFILE_REPLACE_EXISTING : 0u);
    if (!MoveFileExW(source.c_str(), target.c_str(), flags)) {
        return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Atomic rename failed."};
    }
    return {.ok = true, .sha256 = src_read.sha256};
}

AtomicWriteOutcome atomic_delete_regular_file(
        const std::filesystem::path& target,
        const std::string& expected_sha256
)
{
    const auto current = atomic_read_regular_file(target);
    if (!current.ok) {
        return {.ok = false, .error_code = current.error_code, .message = current.message};
    }
    if (!expected_sha256.empty() && current.sha256 != expected_sha256) {
        return {.ok = false, .error_code = "REVISION_CONFLICT", .message = "File SHA-256 mismatch before delete."};
    }
    if (!DeleteFileW(target.c_str())) {
        return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed to delete file."};
    }
    return {.ok = true, .sha256 = current.sha256};
}

BAAS_NAMESPACE_END

#endif // _WIN32
