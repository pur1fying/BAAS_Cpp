#include "BAASExternalIPC.h"

#include <cstdint>
#include <cstring>
#include <thread>
#include <utility>

#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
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
    if (value.find('\0') != std::string::npos) {
        throw Shared_Memory_Error("Shared memory name must not contain embedded NUL characters.");
    }
    std::u16string utf16;
    const BAASUtfValidationResult conv = BAASTextUtil::utf8_to_utf16le(value, utf16);
    if (!conv.ok) {
        throw Shared_Memory_Error("Invalid UTF-8 in shared memory name.");
    }
    std::wstring wide;
    wide.resize(utf16.size());
    if (!utf16.empty()) {
        std::memcpy(wide.data(), utf16.data(), utf16.size() * sizeof(wchar_t));
    }
    return wide;
}

std::size_t query_shm_size(void* p_buf_ptr)
{
    if (p_buf_ptr == nullptr) {
        throw Shared_Memory_Error("Cannot query shared memory size on a null buffer pointer.");
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p_buf_ptr, &mbi, sizeof(mbi)) == 0) {
        const DWORD err = GetLastError();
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

ShmMappingHandle::~ShmMappingHandle() noexcept
{
    reset();
}

ShmMappingHandle::ShmMappingHandle(ShmMappingHandle&& other) noexcept
#ifdef _WIN32
    : h_map_file_(std::exchange(other.h_map_file_, nullptr)),
      mapped_view_(std::exchange(other.mapped_view_, nullptr))
#elif UNIX_LIKE_PLATFORM
    : shm_fd_(std::exchange(other.shm_fd_, -1)),
      mapped_addr_(std::exchange(other.mapped_addr_, nullptr)),
      mapped_size_(std::exchange(other.mapped_size_, 0))
#endif
{
}

ShmMappingHandle& ShmMappingHandle::operator=(ShmMappingHandle&& other) noexcept
{
    if (this != &other) {
        reset();
#ifdef _WIN32
        h_map_file_ = std::exchange(other.h_map_file_, nullptr);
        mapped_view_ = std::exchange(other.mapped_view_, nullptr);
#elif UNIX_LIKE_PLATFORM
        shm_fd_ = std::exchange(other.shm_fd_, -1);
        mapped_addr_ = std::exchange(other.mapped_addr_, nullptr);
        mapped_size_ = std::exchange(other.mapped_size_, 0);
#endif
    }
    return *this;
}

void ShmMappingHandle::reset() noexcept
{
#ifdef _WIN32
    if (mapped_view_ != nullptr) {
        UnmapViewOfFile(mapped_view_);
        mapped_view_ = nullptr;
    }
    if (h_map_file_ != nullptr) {
        CloseHandle(h_map_file_);
        h_map_file_ = nullptr;
    }
#elif UNIX_LIKE_PLATFORM
    if (mapped_addr_ != nullptr && mapped_addr_ != MAP_FAILED && mapped_size_ > 0) {
        munmap(mapped_addr_, mapped_size_);
    }
    mapped_addr_ = nullptr;
    mapped_size_ = 0;
    if (shm_fd_ >= 0) {
        close(shm_fd_);
        shm_fd_ = -1;
    }
#endif
}

unsigned char* ShmMappingHandle::data() const noexcept
{
#ifdef _WIN32
    return static_cast<unsigned char*>(mapped_view_);
#elif UNIX_LIKE_PLATFORM
    return static_cast<unsigned char*>(mapped_addr_);
#else
    return nullptr;
#endif
}

bool ShmMappingHandle::valid() const noexcept
{
#ifdef _WIN32
    return h_map_file_ != nullptr && mapped_view_ != nullptr;
#elif UNIX_LIKE_PLATFORM
    return shm_fd_ >= 0 && mapped_addr_ != nullptr && mapped_addr_ != MAP_FAILED;
#else
    return false;
#endif
}

#ifdef _WIN32
void ShmMappingHandle::set_handle(void* handle) noexcept
{
    if (handle == h_map_file_) {
        return;
    }
    if (mapped_view_ != nullptr) {
        UnmapViewOfFile(mapped_view_);
        mapped_view_ = nullptr;
    }
    if (h_map_file_ != nullptr) {
        CloseHandle(h_map_file_);
    }
    h_map_file_ = handle;
}

void ShmMappingHandle::set_view(void* view) noexcept
{
    if (view == mapped_view_) {
        return;
    }
    if (mapped_view_ != nullptr) {
        UnmapViewOfFile(mapped_view_);
    }
    mapped_view_ = view;
}
#elif UNIX_LIKE_PLATFORM
void ShmMappingHandle::set_fd(int fd) noexcept
{
    if (fd == shm_fd_) {
        return;
    }
    if (shm_fd_ >= 0) {
        close(shm_fd_);
    }
    shm_fd_ = fd;
}

void ShmMappingHandle::set_mapping(
        void* addr,
        std::size_t length
) noexcept
{
    if (addr == mapped_addr_ && length == mapped_size_) {
        return;
    }
    if (mapped_addr_ != nullptr && mapped_addr_ != MAP_FAILED && mapped_size_ > 0) {
        munmap(mapped_addr_, mapped_size_);
    }
    mapped_addr_ = addr;
    mapped_size_ = length;
}
#endif

std::map<std::string, std::shared_ptr<Shared_Memory>> Shared_Memory::shm_map;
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
    if (name.find('\0') != std::string::npos) {
        throw Shared_Memory_Error("Shared memory name must not contain embedded NUL characters.");
    }
    this->shm_name = name;

#ifdef _WIN32
    const std::wstring wide_name = mapping_name(name);
    if (!exclusive && requested_size == 0) {
        // Attach-only mode: open existing segment without creating a new one.
        HANDLE opened = OpenFileMappingW(
                FILE_MAP_ALL_ACCESS,
                FALSE,
                wide_name.c_str()
        );
        if (opened == nullptr) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND) {
                throw Shared_Memory_Error("Cannot create new shared memory with zero size: " + name);
            }
            throw Shared_Memory_Error("OpenFileMapping failed: " + std::to_string(err));
        }
        mapping_.set_handle(opened);
        this->created_by_self = false;
    } else {
        if (requested_size == 0) {
            throw Shared_Memory_Error("Cannot create new shared memory with zero size: " + name);
        }
        const auto size_u64 = static_cast<std::uint64_t>(requested_size);
        const DWORD max_size_high = static_cast<DWORD>((size_u64 >> 32) & 0xFFFFFFFFULL);
        const DWORD max_size_low = static_cast<DWORD>(size_u64 & 0xFFFFFFFFULL);

        // Atomic create-or-open avoids any exists() TOCTOU race and never truncates an existing mapping.
        HANDLE created = CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                nullptr,
                PAGE_READWRITE,
                max_size_high,
                max_size_low,
                wide_name.c_str()
        );
        const DWORD last_err = GetLastError();
        if (created == nullptr) {
            throw Shared_Memory_Error("CreateFileMapping failed: " + std::to_string(last_err));
        }
        mapping_.set_handle(created);
        if (last_err == ERROR_ALREADY_EXISTS) {
            if (exclusive) {
                safe_release();
                throw Shared_Memory_Error("Shared memory already exists: " + name);
            }
            this->created_by_self = false;
        } else {
            this->created_by_self = true;
        }
    }

    void* view = MapViewOfFile(
            mapping_.native_handle(),
            FILE_MAP_ALL_ACCESS,
            0,
            0,
            0
    );
    if (view == nullptr) {
        const DWORD err = GetLastError();
        safe_release();
        throw Shared_Memory_Error("MapViewOfFile failed: " + std::to_string(err));
    }
    mapping_.set_view(view);

    try {
        this->size = query_shm_size(view);
    } catch (...) {
        safe_release();
        throw;
    }
#elif UNIX_LIKE_PLATFORM
    if (!exclusive && requested_size == 0) {
        const int fd = shm_open(name.c_str(), O_RDWR, 0);
        if (fd == -1) {
            const int err = errno;
            if (err == ENOENT) {
                throw Shared_Memory_Error("Cannot create new shared memory with zero size: " + name);
            }
            throw Shared_Memory_Error("shm_open failed: " + std::to_string(err));
        }
        mapping_.set_fd(fd);
        this->created_by_self = false;
        try {
            std::size_t existing_size = query_shm_size(fd);
            for (int wait_step = 0; existing_size == 0 && wait_step < 16; ++wait_step) {
                std::this_thread::yield();
                existing_size = query_shm_size(fd);
            }
            this->size = existing_size;
        } catch (...) {
            safe_release();
            throw;
        }
        if (this->size == 0) {
            safe_release();
            throw Shared_Memory_Error("Existing shared memory has zero size: " + name);
        }
    } else {
        if (requested_size == 0) {
            throw Shared_Memory_Error("Cannot create new shared memory with zero size: " + name);
        }
        constexpr int kMaxOpenRetries = 8;
        bool opened = false;
        for (int attempt = 0; attempt < kMaxOpenRetries; ++attempt) {
            // Try atomic exclusive creation first so we never truncate another owner's existing segment.
            int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
            if (fd != -1) {
                mapping_.set_fd(fd);
                this->created_by_self = true;
                if (ftruncate(fd, static_cast<off_t>(requested_size)) == -1) {
                    const int err = errno;
                    safe_release();
                    throw Shared_Memory_Error("ftruncate failed: " + std::to_string(err));
                }
                try {
                    this->size = query_shm_size(fd);
                } catch (...) {
                    safe_release();
                    throw;
                }
                opened = true;
                break;
            }
            const int create_err = errno;
            if (create_err != EEXIST) {
                throw Shared_Memory_Error("shm_open failed: " + std::to_string(create_err));
            }
            if (exclusive) {
                throw Shared_Memory_Error("Shared memory already exists: " + name);
            }

            // Segment already exists: attach read-write without O_CREAT and without ftruncate.
            fd = shm_open(name.c_str(), O_RDWR, 0);
            if (fd != -1) {
                mapping_.set_fd(fd);
                this->created_by_self = false;
                try {
                    std::size_t existing_size = query_shm_size(fd);
                    for (int wait_step = 0; existing_size == 0 && wait_step < 16; ++wait_step) {
                        std::this_thread::yield();
                        existing_size = query_shm_size(fd);
                    }
                    if (existing_size == 0) {
                        safe_release();
                        throw Shared_Memory_Error("Existing shared memory has zero size: " + name);
                    }
                    this->size = existing_size;
                } catch (...) {
                    safe_release();
                    throw;
                }
                opened = true;
                break;
            }
            const int open_err = errno;
            if (open_err != ENOENT) {
                throw Shared_Memory_Error("shm_open failed: " + std::to_string(open_err));
            }
            // Segment was unlinked concurrently between EEXIST and open; retry creation.
        }
        if (!opened) {
            throw Shared_Memory_Error("Concurrent shared memory contention exceeded retry limit: " + name);
        }
    }

    void* addr = mmap(
            nullptr,
            this->size,
            PROT_READ | PROT_WRITE,
            MAP_SHARED,
            mapping_.native_fd(),
            0
    );
    if (addr == MAP_FAILED) {
        const int err = errno;
        safe_release();
        throw Shared_Memory_Error("mmap failed: " + std::to_string(err));
    }
    mapping_.set_mapping(addr, this->size);
#endif

    if (data != nullptr && requested_size > 0) {
        if (put_data(data, requested_size, 0) != 0) {
            safe_release();
            throw Shared_Memory_Error("Initial shared memory payload exceeds mapped size.");
        }
    }
}

shm_core::~shm_core() noexcept
{
    safe_release();
}

shm_core::shm_core(shm_core&& other) noexcept
    : mapping_(std::move(other.mapping_)),
      shm_name(std::move(other.shm_name)),
      size(std::exchange(other.size, 0)),
      created_by_self(std::exchange(other.created_by_self, false))
{
    other.shm_name.clear();
}

shm_core& shm_core::operator=(shm_core&& other) noexcept
{
    if (this != &other) {
        safe_release();
        mapping_ = std::move(other.mapping_);
        shm_name = std::move(other.shm_name);
        size = std::exchange(other.size, 0);
        created_by_self = std::exchange(other.created_by_self, false);
        other.shm_name.clear();
    }
    return *this;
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
    mapping_.reset();
#if UNIX_LIKE_PLATFORM
    if (created_by_self) {
        created_by_self = false;
        if (!shm_name.empty()) {
            shm_unlink(shm_name.c_str());
        }
    }
#else
    created_by_self = false;
#endif
    size = 0;
}

Shared_Memory::Shared_Memory(
        PassKey,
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

unsigned char* Shared_Memory::data() const noexcept
{
    return shm.get_data();
}

std::size_t Shared_Memory::size() const noexcept
{
    return shm.size;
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
        if (it != shm_map.end() && it->second != nullptr) {
            if (size != 0 && data != nullptr) {
                if (it->second->put_data(data, size) != 0) {
                    return nullptr;
                }
            }
            return it->second.get();
        }
        auto shared_memory = std::make_shared<Shared_Memory>(PassKey{}, name, size, data);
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
    std::shared_ptr<Shared_Memory> entry;
    {
        std::lock_guard<std::mutex> lock(shm_map_mutex);
        auto it = shm_map.find(name);
        if (it == shm_map.end() || it->second == nullptr) {
            return 1;
        }
        entry = it->second;
    }
    return entry->put_data(data, size, offset);
}

int Shared_Memory::get_shared_memory_data(
        const std::string& name,
        unsigned char* put_data_ptr,
        std::size_t size,
        std::size_t offset
) noexcept
{
    std::shared_ptr<Shared_Memory> entry;
    {
        std::lock_guard<std::mutex> lock(shm_map_mutex);
        auto it = shm_map.find(name);
        if (it == shm_map.end() || it->second == nullptr) {
            return 1;
        }
        entry = it->second;
    }
    if (offset > entry->shm.size || size > entry->shm.size - offset) {
        return -2;
    }
    if (size == 0) {
        return 0;
    }
    if (put_data_ptr == nullptr) {
        return -1;
    }
    unsigned char* src = entry->shm.get_data();
    if (src == nullptr) {
        return -1;
    }
    std::memcpy(put_data_ptr, src + offset, size);
    return 0;
}

int Shared_Memory::release_shared_memory(const std::string& name) noexcept
{
    std::shared_ptr<Shared_Memory> removed;
    {
        std::lock_guard<std::mutex> lock(shm_map_mutex);
        auto it = shm_map.find(name);
        if (it == shm_map.end()) {
            return 1;
        }
        removed = std::move(it->second);
        shm_map.erase(it);
    }
    // Destroy outside lock; if any caller holds a shared handle, mapping stays alive until released.
    removed.reset();
    return 0;
}

std::size_t Shared_Memory::get_shared_memory_size(const std::string& name) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end() || it->second == nullptr) {
        return 0;
    }
    return it->second->shm.size;
}

std::shared_ptr<unsigned char> Shared_Memory::get_data_ptr(const std::string& name) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end() || it->second == nullptr) {
        return {};
    }
    unsigned char* ptr = it->second->get_data();
    if (ptr == nullptr) {
        return {};
    }
    return std::shared_ptr<unsigned char>(it->second, ptr);
}

std::shared_ptr<Shared_Memory> Shared_Memory::acquire(const std::string& name) noexcept
{
    std::lock_guard<std::mutex> lock(shm_map_mutex);
    auto it = shm_map.find(name);
    if (it == shm_map.end()) {
        return {};
    }
    return it->second;
}

void Shared_Memory::release_all() noexcept
{
    std::map<std::string, std::shared_ptr<Shared_Memory>> to_release;
    {
        std::lock_guard<std::mutex> lock(shm_map_mutex);
        to_release.swap(shm_map);
    }
    to_release.clear();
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
    if (name == nullptr || name[0] == '\0') {
        return false;
    }
    try {
        baas::ShmMappingHandle probe;
#ifdef _WIN32
        HANDLE hFileMapping = OpenFileMappingW(
                FILE_MAP_READ,
                FALSE,
                baas::mapping_name(name).c_str()
        );
        if (hFileMapping == nullptr) {
            return false;
        }
        probe.set_handle(hFileMapping);
        return true;
#elif UNIX_LIKE_PLATFORM
        const int shm_fd = shm_open(name, O_RDONLY, 0);
        if (shm_fd == -1) {
            return false;
        }
        probe.set_fd(shm_fd);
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
    if (name == nullptr || name[0] == '\0') {
        return 0;
    }
    try {
        std::size_t sz = 0;
        baas::ShmMappingHandle probe;
#ifdef _WIN32
        HANDLE hFileMapping = OpenFileMappingW(
                FILE_MAP_READ,
                FALSE,
                baas::mapping_name(name).c_str()
        );
        if (hFileMapping != nullptr) {
            probe.set_handle(hFileMapping);
            void* pBuf = MapViewOfFile(
                    hFileMapping,
                    FILE_MAP_READ,
                    0,
                    0,
                    0
            );
            if (pBuf != nullptr) {
                probe.set_view(pBuf);
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(pBuf, &mbi, sizeof(mbi)) != 0) {
                    sz = mbi.RegionSize;
                }
            }
        }
#elif UNIX_LIKE_PLATFORM
        const int shm_fd = shm_open(name, O_RDONLY, 0);
        if (shm_fd != -1) {
            probe.set_fd(shm_fd);
            struct stat sb{};
            if (fstat(shm_fd, &sb) == 0) {
                sz = static_cast<std::size_t>(sb.st_size);
            }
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
