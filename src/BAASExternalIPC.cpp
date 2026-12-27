#include "BAASExternalIPC.h"

#include <cstdint>
#include <cstring>
#include <filesystem>

#include "log/BAASModuleLogger.h"

#ifdef _WIN32
    #include <windows.h>
#elif UNIX_LIKE_PLATFORM
    #include <cerrno>
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

BAAS_NAMESPACE_BEGIN

#ifdef _WIN32
static std::wstring mapping_name(const std::string& value)
{
    return std::filesystem::path(std::u8string(value.begin(), value.end())).wstring();
}

std::size_t query_shm_size(void* p_buf_ptr)
{
    if (p_buf_ptr == nullptr) {
        throw Shared_Memory_Error("Cannot query shared memory size on a null buffer pointer.");
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p_buf_ptr, &mbi, sizeof(mbi)) == 0) {
        DWORD err = GetLastError();
        throw Shared_Memory_Error(
                "Failed to query shared memory size with VirtualQuery. Error code: " + std::to_string(err)
        );
    }
    return mbi.RegionSize;
}
#elif UNIX_LIKE_PLATFORM
std::size_t query_shm_size(int shm_fd)
{
    if (shm_fd < 0) {
        throw Shared_Memory_Error("Cannot query shared memory size on an invalid file descriptor.");
    }
    struct stat sb{};
    if (fstat(shm_fd, &sb) != 0) {
        throw Shared_Memory_Error(
                "Failed to query shared memory size with fstat. Error code: " + std::to_string(errno)
        );
    }
    return static_cast<std::size_t>(sb.st_size);
}
#endif

std::map<std::string, std::unique_ptr<Shared_Memory>> Shared_Memory::shm_map;
std::mutex Shared_Memory::shm_map_mutex;

shm_core::shm_core(
        const std::string& name,
        std::size_t requested_size,
        const unsigned char* data,
        bool exclusive
)
{
    if (name.empty()) {
        throw Shared_Memory_Error("Shared memory name must not be empty.");
    }
    this->shm_name = name;

    if (!exclusive && shared_memory_exists(name.c_str())) {
#ifdef _WIN32
        this->hMapFile = OpenFileMappingW(
                FILE_MAP_ALL_ACCESS,
                FALSE,
                mapping_name(name).c_str()
        );
        if (this->hMapFile == nullptr) {
            DWORD err = GetLastError();
            throw Shared_Memory_Error("OpenFileMapping failed: " + std::to_string(err));
        }
        this->pBuf = MapViewOfFile(
                this->hMapFile,
                FILE_MAP_ALL_ACCESS,
                0,
                0,
                0
        );
        if (this->pBuf == nullptr) {
            DWORD err = GetLastError();
            CloseHandle(this->hMapFile);
            this->hMapFile = nullptr;
            throw Shared_Memory_Error("MapViewOfFile failed: " + std::to_string(err));
        }
        try {
            this->size = query_shm_size(this->pBuf);
        } catch (...) {
            safe_release();
            throw;
        }
#elif UNIX_LIKE_PLATFORM
        this->shm_fd = shm_open(name.c_str(), O_RDWR, 0);
        if (this->shm_fd == -1) {
            throw Shared_Memory_Error("shm_open failed: " + std::to_string(errno));
        }
        try {
            this->size = query_shm_size(this->shm_fd);
        } catch (...) {
            safe_release();
            throw;
        }
        this->shm_address = mmap(
                nullptr,
                this->size,
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                this->shm_fd,
                0
        );
        if (this->shm_address == MAP_FAILED) {
            int err = errno;
            this->shm_address = nullptr;
            safe_release();
            throw Shared_Memory_Error("mmap failed: " + std::to_string(err));
        }
#endif
    } else {
        if (requested_size == 0) {
            throw Shared_Memory_Error("Cannot create new shared memory with zero size: " + name);
        }
#ifdef _WIN32
        const auto size_u64 = static_cast<std::uint64_t>(requested_size);
        const DWORD max_size_high = static_cast<DWORD>((size_u64 >> 32) & 0xFFFFFFFFULL);
        const DWORD max_size_low = static_cast<DWORD>(size_u64 & 0xFFFFFFFFULL);
        this->hMapFile = CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                nullptr,
                PAGE_READWRITE,
                max_size_high,
                max_size_low,
                mapping_name(name).c_str()
        );
        if (exclusive && this->hMapFile != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(this->hMapFile);
            this->hMapFile = nullptr;
            throw Shared_Memory_Error("Shared memory already exists");
        }
        if (this->hMapFile == nullptr) {
            DWORD err = GetLastError();
            throw Shared_Memory_Error("CreateFileMapping failed: " + std::to_string(err));
        }
        this->pBuf = MapViewOfFile(
                this->hMapFile,
                FILE_MAP_ALL_ACCESS,
                0,
                0,
                0
        );
        if (this->pBuf == nullptr) {
            DWORD err = GetLastError();
            CloseHandle(this->hMapFile);
            this->hMapFile = nullptr;
            throw Shared_Memory_Error("MapViewOfFile failed: " + std::to_string(err));
        }
        try {
            this->size = query_shm_size(this->pBuf);
        } catch (...) {
            safe_release();
            throw;
        }
#elif UNIX_LIKE_PLATFORM
        this->shm_fd = shm_open(name.c_str(), O_CREAT | O_RDWR | (exclusive ? O_EXCL : 0), 0600);
        if (this->shm_fd == -1) {
            throw Shared_Memory_Error("shm_open failed: " + std::to_string(errno));
        }
        this->created_by_self = true;
        if (ftruncate(this->shm_fd, static_cast<off_t>(requested_size)) == -1) {
            int err = errno;
            safe_release();
            throw Shared_Memory_Error("ftruncate failed: " + std::to_string(err));
        }
        try {
            this->size = query_shm_size(this->shm_fd);
        } catch (...) {
            safe_release();
            throw;
        }
        this->shm_address = mmap(
                nullptr,
                this->size,
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                this->shm_fd,
                0
        );
        if (this->shm_address == MAP_FAILED) {
            int err = errno;
            this->shm_address = nullptr;
            safe_release();
            throw Shared_Memory_Error("mmap failed: " + std::to_string(err));
        }
#endif
    }

    if (data != nullptr && requested_size > 0) {
        if (put_data(data, requested_size, 0) != 0) {
            safe_release();
            throw Shared_Memory_Error("Initial shared memory payload exceeds mapped size.");
        }
    }
}

int shm_core::put_data(
        const unsigned char* data,
        std::size_t sz,
        std::size_t offset
) const noexcept
{
    if (sz == 0) {
        return 0;
    }
    if (data == nullptr) {
        return -1;
    }
    if (offset > size || sz > size - offset) {
        return -1;
    }
    unsigned char* dst = get_data();
    if (dst == nullptr) {
        return -1;
    }
    std::memcpy(dst + offset, data, sz);
    return 0;
}

void shm_core::safe_release() noexcept
{
#ifdef _WIN32
    if (pBuf != nullptr) {
        UnmapViewOfFile(pBuf);
        pBuf = nullptr;
    }
    if (hMapFile != nullptr) {
        CloseHandle(hMapFile);
        hMapFile = nullptr;
    }
#elif UNIX_LIKE_PLATFORM
    if (shm_address != nullptr && shm_address != MAP_FAILED) {
        munmap(shm_address, size);
        shm_address = nullptr;
    }
    if (shm_fd >= 0) {
        close(shm_fd);
        shm_fd = -1;
    }
    if (created_by_self && !shm_name.empty()) {
        shm_unlink(shm_name.c_str());
    }
#endif
    size = 0;
}

Shared_Memory::Shared_Memory(
        const std::string& name,
        std::size_t size,
        const unsigned char* data
)
    : shm(name, size, data)
{
}

Shared_Memory::~Shared_Memory() noexcept
{
    release();
}

int Shared_Memory::put_data(
        const unsigned char* data,
        std::size_t sz,
        std::size_t offset
) const noexcept
{
    return shm.put_data(data, sz, offset);
}

unsigned char* Shared_Memory::get_data() const noexcept
{
    return shm.get_data();
}

void Shared_Memory::release() noexcept
{
    shm.safe_release();
}

void* Shared_Memory::get_shared_memory(
        const std::string& name,
        std::size_t size,
        const unsigned char* data
)
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    try {
        auto it = shm_map.find(name);
        if (it != shm_map.end()) {
            if (size != 0 && data != nullptr) {
                if (it->second->put_data(data, size) != 0) {
                    return nullptr;
                }
            }
            return it->second.get();
        }
        std::unique_ptr<Shared_Memory> shared_memory(new Shared_Memory(name, size, data));
        void* raw_handle = shared_memory.get();
        shm_map.emplace(name, std::move(shared_memory));
        return raw_handle;
    } catch (const Shared_Memory_Error&) {
        return nullptr;
    } catch (const std::exception& e) {
        static const auto kLog = baas_get_logger("ipc.shm");
        BAAS_LOG_ERROR(kLog, "ipc.shm.get_failed", "name", name, "error", e.what());
        return nullptr;
    }
}

int Shared_Memory::set_shared_memory_data(
        const std::string& name,
        std::size_t size,
        const unsigned char* data,
        std::size_t offset
) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end()) {
        return 1;
    }
    return it->second->put_data(data, size, offset);
}

int Shared_Memory::get_shared_memory_data(
        const std::string& name,
        unsigned char* put_data_ptr,
        std::size_t size,
        std::size_t offset
) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end()) {
        return 1;
    }
    if (offset > it->second->shm.size || size > it->second->shm.size - offset) {
        return -2;
    }
    if (size == 0) {
        return 0;
    }
    if (put_data_ptr == nullptr) {
        return -1;
    }
    unsigned char* src = it->second->shm.get_data();
    if (src == nullptr) {
        return -1;
    }
    std::memcpy(put_data_ptr, src + offset, size);
    return 0;
}

int Shared_Memory::release_shared_memory(const std::string& name) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end()) {
        return 1;
    }
    it->second->release();
    shm_map.erase(it);
    return 0;
}

std::size_t Shared_Memory::get_shared_memory_size(const std::string& name) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end()) {
        return 0;
    }
    return it->second->shm.size;
}

unsigned char* Shared_Memory::get_data_ptr(const std::string& name) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end()) {
        return nullptr;
    }
    return it->second->get_data();
}

void Shared_Memory::release_all() noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    for (auto& [_, entry] : shm_map) {
        entry->release();
    }
    shm_map.clear();
}

BAAS_NAMESPACE_END

extern "C" {

void* get_shared_memory(
        const char* name,
        std::size_t size,
        const unsigned char* data
)
{
    if (name == nullptr) {
        return nullptr;
    }
    try {
        return baas::Shared_Memory::get_shared_memory(name, size, data);
    } catch (...) {
        return nullptr;
    }
}

int set_shared_memory_data(
        const char* name,
        std::size_t size,
        const unsigned char* data
)
{
    if (name == nullptr) {
        return -1;
    }
    try {
        return baas::Shared_Memory::set_shared_memory_data(name, size, data);
    } catch (...) {
        return -1;
    }
}

int release_shared_memory(const char* name)
{
    if (name == nullptr) {
        return -1;
    }
    try {
        return baas::Shared_Memory::release_shared_memory(name);
    } catch (...) {
        return -1;
    }
}

bool shared_memory_exists(const char* name)
{
    if (name == nullptr) {
        return false;
    }
    try {
#ifdef _WIN32
        HANDLE hFileMapping = OpenFileMappingW(
                FILE_MAP_READ,
                FALSE,
                baas::mapping_name(name).c_str()
        );
        if (hFileMapping == nullptr) {
            return false;
        }
        CloseHandle(hFileMapping);
        return true;
#elif UNIX_LIKE_PLATFORM
        int shm_fd = shm_open(name, O_RDONLY, 0);
        if (shm_fd == -1) {
            return false;
        }
        close(shm_fd);
        return true;
#else
        return false;
#endif
    } catch (...) {
        return false;
    }
}

std::size_t get_shared_memory_size(const char* name)
{
    if (name == nullptr) {
        return 0;
    }
    try {
        std::size_t sz = 0;
#ifdef _WIN32
        HANDLE hFileMapping = OpenFileMappingW(
                FILE_MAP_READ,
                FALSE,
                baas::mapping_name(name).c_str()
        );
        if (hFileMapping != nullptr) {
            void* pBuf = MapViewOfFile(
                    hFileMapping,
                    FILE_MAP_READ,
                    0,
                    0,
                    0
            );
            if (pBuf != nullptr) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(pBuf, &mbi, sizeof(mbi)) != 0) {
                    sz = mbi.RegionSize;
                }
                UnmapViewOfFile(pBuf);
            }
            CloseHandle(hFileMapping);
        }
#elif UNIX_LIKE_PLATFORM
        int shm_fd = shm_open(name, O_RDONLY, 0);
        if (shm_fd != -1) {
            struct stat sb{};
            if (fstat(shm_fd, &sb) == 0) {
                sz = static_cast<std::size_t>(sb.st_size);
            }
            close(shm_fd);
        }
#endif
        return sz;
    } catch (...) {
        return 0;
    }
}

int get_shared_memory_data(
        const char* name,
        unsigned char* put_data_ptr,
        std::size_t size
)
{
    if (name == nullptr) {
        return -1;
    }
    try {
        return baas::Shared_Memory::get_shared_memory_data(name, put_data_ptr, size);
    } catch (...) {
        return -1;
    }
}

} // extern "C"
