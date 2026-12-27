#ifndef BAAS_CPP_BAASEXTERNALIPC_H_
#define BAAS_CPP_BAASEXTERNALIPC_H_

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "BAASExceptions.h"
#include "BAASExport.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

#ifdef _WIN32
std::size_t query_shm_size(void* p_buf_ptr);
#elif UNIX_LIKE_PLATFORM
std::size_t query_shm_size(int shm_fd);
#endif

// Move-only RAII wrapper for OS shared memory handle and mapped address.
class ShmMappingHandle {
public:
    ShmMappingHandle() noexcept = default;
    ~ShmMappingHandle() noexcept;

    ShmMappingHandle(const ShmMappingHandle&) = delete;
    ShmMappingHandle& operator=(const ShmMappingHandle&) = delete;

    ShmMappingHandle(ShmMappingHandle&& other) noexcept;
    ShmMappingHandle& operator=(ShmMappingHandle&& other) noexcept;

    void reset() noexcept;

    [[nodiscard]] unsigned char* data() const noexcept;

    [[nodiscard]] bool valid() const noexcept;

#ifdef _WIN32
    void set_handle(void* handle) noexcept;
    void set_view(void* view) noexcept;
    [[nodiscard]] void* native_handle() const noexcept { return h_map_file_; }
    [[nodiscard]] void* native_view() const noexcept { return mapped_view_; }
#elif UNIX_LIKE_PLATFORM
    void set_fd(int fd) noexcept;
    void set_mapping(
            void* addr,
            std::size_t length
    ) noexcept;
    [[nodiscard]] int native_fd() const noexcept { return shm_fd_; }
    [[nodiscard]] void* native_addr() const noexcept { return mapped_addr_; }
#endif

private:
#ifdef _WIN32
    void* h_map_file_ = nullptr;
    void* mapped_view_ = nullptr;
#elif UNIX_LIKE_PLATFORM
    int shm_fd_ = -1;
    void* mapped_addr_ = nullptr;
    std::size_t mapped_size_ = 0;
#endif
};

struct shm_core {
public:
    shm_core() noexcept = default;

    shm_core(
            const std::string& name,
            std::size_t size,
            const unsigned char* data = nullptr,
            bool exclusive = false
    );

    ~shm_core() noexcept;

    shm_core(const shm_core&) = delete;
    shm_core& operator=(const shm_core&) = delete;

    shm_core(shm_core&& other) noexcept;
    shm_core& operator=(shm_core&& other) noexcept;

    int put_data(
            const unsigned char* data,
            std::size_t sz,
            std::size_t offset = 0
    ) const noexcept;

    void safe_release() noexcept;

    [[nodiscard]] inline unsigned char* get_data() const noexcept
    {
        return mapping_.data();
    }

    [[nodiscard]] inline bool is_owner() const noexcept
    {
        return created_by_self;
    }

    ShmMappingHandle mapping_;
    std::string shm_name;
    std::size_t size = 0;
    bool created_by_self = false;
};

class Shared_Memory {
private:
    struct PassKey {
        explicit PassKey() = default;
    };

public:
    Shared_Memory(
            PassKey,
            const std::string& name,
            std::size_t size = 0,
            const unsigned char* data = nullptr
    );

    static void* get_shared_memory(
            const std::string& name,
            std::size_t size = 0,
            const unsigned char* data = nullptr
    );

    static int set_shared_memory_data(
            const std::string& name,
            std::size_t size,
            const unsigned char* data,
            std::size_t offset = 0
    ) noexcept;

    static int release_shared_memory(const std::string& name) noexcept;

    static std::size_t get_shared_memory_size(const std::string& name) noexcept;

    static int get_shared_memory_data(
            const std::string& name,
            unsigned char* put_data_ptr,
            std::size_t size = 0,
            std::size_t offset = 0
    ) noexcept;

    // Returns a lifetime-pinned pointer sharing ownership of the underlying mapping.
    static std::shared_ptr<unsigned char> get_data_ptr(const std::string& name) noexcept;

    // Returns shared ownership of the registered Shared_Memory entry, or null if absent.
    static std::shared_ptr<Shared_Memory> acquire(const std::string& name) noexcept;

    static void release_all() noexcept;

    [[nodiscard]] unsigned char* data() const noexcept;

    [[nodiscard]] std::size_t size() const noexcept;

    ~Shared_Memory() noexcept;

    Shared_Memory(const Shared_Memory&) = delete;
    Shared_Memory& operator=(const Shared_Memory&) = delete;

private:
    int put_data(
            const unsigned char* data,
            std::size_t size,
            std::size_t offset = 0
    ) const noexcept;

    void release() noexcept;

    [[nodiscard]] unsigned char* get_data() const noexcept;

    shm_core shm;

    static std::map<std::string, std::shared_ptr<Shared_Memory>> shm_map;
    static std::mutex shm_map_mutex;
};

class Shared_Memory_Error : public BAASException {
public:
    explicit Shared_Memory_Error(const std::string& message)
        : BAASException(message)
    {
    }
};

BAAS_NAMESPACE_END

#ifdef __cplusplus
extern "C" {
#endif

BAAS_API void* get_shared_memory(
        const char* name,
        std::size_t size,
        const unsigned char* data
);

BAAS_API int set_shared_memory_data(
        const char* name,
        std::size_t size,
        const unsigned char* data
);

BAAS_API int release_shared_memory(const char* name);

BAAS_API bool shared_memory_exists(const char* name);

BAAS_API std::size_t get_shared_memory_size(const char* name);

BAAS_API int get_shared_memory_data(
        const char* name,
        unsigned char* data,
        std::size_t size
);

#ifdef __cplusplus
}
#endif

#endif // BAAS_CPP_BAASEXTERNALIPC_H_
