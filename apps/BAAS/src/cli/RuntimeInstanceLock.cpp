#include "cli/RuntimeInstanceLock.h"

#include <array>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

BAAS_NAMESPACE_BEGIN

std::string random_ipc_token()
{
    std::array<unsigned char, 32> bytes{};
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        throw std::runtime_error("Randomness unavailable");
    }
#else
    std::ifstream input("/dev/urandom", std::ios::binary);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
        throw std::runtime_error("Randomness unavailable");
    }
#endif
    std::string token;
    const std::string hex = "0123456789abcdef";
    for (const auto byte : bytes) {
        token += hex[byte >> 4];
        token += hex[byte & 15];
    }
    return token;
}

std::filesystem::path private_runtime_root()
{
#ifdef _WIN32
    const auto base = _wgetenv(L"LOCALAPPDATA");
#else
    const auto base = std::getenv("HOME");
#endif
    if (!base || !std::filesystem::path(base).is_absolute()) {
        throw std::runtime_error("No private runtime directory");
    }
    return std::filesystem::path(base) / ".baas" / "runtime";
}

struct RuntimeInstanceLock::Handle {
#ifdef _WIN32
    HANDLE file = INVALID_HANDLE_VALUE;
    ~Handle()
    {
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
        }
    }
#else
    int file = -1;
    ~Handle()
    {
        if (file >= 0) {
            close(file);
        }
    }
#endif
};

RuntimeInstanceLock::RuntimeInstanceLock(const std::filesystem::path& file)
    : handle_(std::make_unique<Handle>()), file_(std::filesystem::absolute(file))
{
    const auto directory = file_.parent_path();
    std::filesystem::create_directories(directory);
    if (std::filesystem::is_symlink(directory) || std::filesystem::is_symlink(file_)) {
        throw std::runtime_error("Invalid runtime path");
    }
    auto path = file_;
    path += ".lock";
#ifdef _WIN32
    handle_->file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    OVERLAPPED offset{};
    if (handle_->file == INVALID_HANDLE_VALUE ||
        !LockFileEx(handle_->file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &offset)) {
        throw std::runtime_error("Runtime instance unavailable");
    }
#else
    handle_->file = open(path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (handle_->file < 0 || flock(handle_->file, LOCK_EX | LOCK_NB) != 0) {
        throw std::runtime_error("Runtime instance unavailable");
    }
#endif
    if (std::filesystem::exists(file_)) {
        if (!std::filesystem::is_regular_file(file_) || std::filesystem::file_size(file_) > 16384) {
            throw std::runtime_error("Invalid runtime file");
        }
        std::ifstream input(file_);
        const auto old = nlohmann::json::parse(input);
        if (old.value("role", "") != "ocr_serve" || old.value("event", "") != "ready") {
            throw std::runtime_error("Refusing to overwrite an unrelated file");
        }
    }
}

RuntimeInstanceLock::~RuntimeInstanceLock()
{
    if (published_.empty()) {
        return;
    }
    try {
        std::error_code ignored;
        if (std::filesystem::is_symlink(file_) || std::filesystem::file_size(file_) != published_.size()) {
            return;
        }
        std::ifstream input(file_, std::ios::binary);
        std::string actual(published_.size(), ' ');
        if (input.read(actual.data(), actual.size()) && actual == published_) {
            input.close();
            std::filesystem::remove(file_, ignored);
        }
    } catch (...) {
        // Leave an unrelated or inaccessible record untouched.
    }
}

void RuntimeInstanceLock::publish(const std::string& data)
{
    auto temp = file_;
    temp += "." + random_ipc_token().substr(0, 16);
    bool written = false;
#ifdef _WIN32
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
        throw std::runtime_error("Cannot protect runtime file");
    }
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    Handle output;
    output.file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, &security, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(descriptor);
    if (output.file == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Cannot create runtime file");
    }
    DWORD size = 0;
    written = WriteFile(output.file, data.data(), static_cast<DWORD>(data.size()), &size, nullptr) &&
              size == data.size() && FlushFileBuffers(output.file);
    CloseHandle(output.file);
    output.file = INVALID_HANDLE_VALUE;
#else
    Handle output;
    output.file = open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (output.file < 0) {
        throw std::runtime_error("Cannot create runtime file");
    }
    written = write(output.file, data.data(), data.size()) == static_cast<ssize_t>(data.size()) &&
              fsync(output.file) == 0;
#endif
    std::error_code error;
    if (written) {
        std::filesystem::rename(temp, file_, error);
    }
    if (!written || error) {
        std::filesystem::remove(temp, error);
        throw std::runtime_error("Cannot publish runtime file");
    }
    published_ = data;
}

BAAS_NAMESPACE_END
