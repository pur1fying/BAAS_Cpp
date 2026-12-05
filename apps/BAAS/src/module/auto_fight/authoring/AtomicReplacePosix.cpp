#include "module/auto_fight/authoring/AtomicFile.h"

#ifndef _WIN32

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

#include "module/auto_fight/workflow/AuthoringHash.h"

BAAS_NAMESPACE_BEGIN

namespace {

class ScopedPosixFd {
public:
    explicit ScopedPosixFd(int fd = -1) noexcept : fd_(fd)
    {
    }

    ~ScopedPosixFd()
    {
        close();
    }

    ScopedPosixFd(const ScopedPosixFd&) = delete;
    ScopedPosixFd& operator=(const ScopedPosixFd&) = delete;

    [[nodiscard]] int get() const noexcept
    {
        return fd_;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return fd_ >= 0;
    }

    void close() noexcept
    {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
};

} // namespace

AtomicReadOutcome atomic_read_regular_file(
        const std::filesystem::path& target,
        std::size_t max_bytes
)
{
    ScopedPosixFd fd(::open(target.c_str(), O_RDONLY | O_NOFOLLOW));
    if (!fd.valid()) {
        if (errno == ELOOP) {
            return {.ok = false, .exists = true, .error_code = "SYMLINK_ESCAPE_REJECTED", .message = "Symlink target rejected."};
        }
        if (errno == ENOENT) {
            return {.ok = false, .exists = false, .error_code = "FILE_NOT_FOUND", .message = "Workflow file does not exist."};
        }
        return {.ok = false, .exists = false, .error_code = "FILE_READ_ERROR", .message = "Failed to open workflow file."};
    }

    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return {.ok = false, .exists = true, .error_code = "NOT_A_REGULAR_FILE", .message = "Target is not a regular file."};
    }
    if (static_cast<std::size_t>(st.st_size) > max_bytes) {
        return {.ok = false, .exists = true, .error_code = "FILE_TOO_LARGE", .message = "Workflow file exceeds 8 MiB limit."};
    }

    std::string content(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t n = ::read(fd.get(), content.data() + offset, content.size() - offset);
        if (n <= 0) {
            return {.ok = false, .exists = true, .error_code = "FILE_READ_ERROR", .message = "Failed while reading workflow file."};
        }
        offset += static_cast<std::size_t>(n);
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

    struct stat existing_st{};
    if (::lstat(target.c_str(), &existing_st) == 0) {
        if (S_ISLNK(existing_st.st_mode) || !S_ISREG(existing_st.st_mode)) {
            return {.ok = false, .error_code = "SYMLINK_ESCAPE_REJECTED", .message = "Refusing to overwrite symlink or non-regular file."};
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

    static std::atomic<unsigned long long> seq{0};
    const std::filesystem::path temp_path = target.parent_path() /
            ("." + target.filename().string() + ".baas-tmp-" +
             std::to_string(static_cast<unsigned long long>(::getpid())) + "-" +
             std::to_string(++seq));

    {
        ScopedPosixFd tmp(::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644));
        if (!tmp.valid()) {
            return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed to create temporary sibling file."};
        }
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t n = ::write(tmp.get(), bytes.data() + offset, bytes.size() - offset);
            if (n <= 0) {
                tmp.close();
                ::unlink(temp_path.c_str());
                return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed while writing temporary file."};
            }
            offset += static_cast<std::size_t>(n);
        }
        if (::fsync(tmp.get()) != 0) {
            tmp.close();
            ::unlink(temp_path.c_str());
            return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed to fsync temporary file."};
        }
    }

    if (!allow_overwrite) {
        if (::link(temp_path.c_str(), target.c_str()) != 0) {
            const int link_err = errno;
            ::unlink(temp_path.c_str());
            if (link_err == EEXIST) {
                return {.ok = false, .error_code = "OVERWRITE_REQUIRED", .message = "Target file already exists."};
            }
            return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Atomic link failed."};
        }
        ::unlink(temp_path.c_str());
    } else if (::rename(temp_path.c_str(), target.c_str()) != 0) {
        ::unlink(temp_path.c_str());
        return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Atomic rename failed."};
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
    struct stat dst_st{};
    if (::lstat(target.c_str(), &dst_st) == 0) {
        if (S_ISLNK(dst_st.st_mode) || !S_ISREG(dst_st.st_mode)) {
            return {.ok = false, .error_code = "SYMLINK_ESCAPE_REJECTED", .message = "Destination is a symlink or non-regular file."};
        }
        if (!allow_overwrite) {
            return {.ok = false, .error_code = "OVERWRITE_REQUIRED", .message = "Destination already exists; set overwrite=true explicitly."};
        }
    }
    if (::rename(source.c_str(), target.c_str()) != 0) {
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
    if (::unlink(target.c_str()) != 0) {
        return {.ok = false, .error_code = "FILESYSTEM_ERROR", .message = "Failed to delete file."};
    }
    return {.ok = true, .sha256 = current.sha256};
}

BAAS_NAMESPACE_END

#endif // !_WIN32
