#ifndef BAAS_CPP_UTILS_BAASNPYIO_H_
#define BAAS_CPP_UTILS_BAASNPYIO_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum class NpyDtype : std::uint8_t {
    INT8,
    UINT8,
    INT16,
    UINT16,
    INT32,
    UINT32,
    INT64,
    UINT64,
    FLOAT32,
    FLOAT64
};

struct NpyArray {
    NpyDtype dtype = NpyDtype::UINT8;
    std::vector<std::size_t> shape;
    std::vector<std::uint8_t> data;

    [[nodiscard]] std::size_t element_count() const noexcept;

    [[nodiscard]] std::size_t element_size() const noexcept;
};

class BAASNpyIO {
public:
    [[nodiscard]] static std::string dtype_to_descr(NpyDtype dtype);

    [[nodiscard]] static NpyDtype descr_to_dtype(const std::string& descr);

    [[nodiscard]] static std::size_t dtype_size(NpyDtype dtype) noexcept;

    static void write_raw(
            const std::filesystem::path& path,
            NpyDtype dtype,
            const std::vector<std::size_t>& shape,
            const std::vector<std::uint8_t>& raw_bytes
    );

    [[nodiscard]] static NpyArray read_raw(const std::filesystem::path& path);

    template <typename T>
    static void write_typed(
            const std::filesystem::path& path,
            const std::vector<std::size_t>& shape,
            const std::vector<T>& values
    );

    template <typename T>
    [[nodiscard]] static std::vector<T> read_typed(
            const std::filesystem::path& path,
            std::vector<std::size_t>& out_shape
    );
};

template <typename T>
[[nodiscard]] NpyDtype npy_dtype_of() noexcept;

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::int8_t>() noexcept
{
    return NpyDtype::INT8;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::uint8_t>() noexcept
{
    return NpyDtype::UINT8;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::int16_t>() noexcept
{
    return NpyDtype::INT16;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::uint16_t>() noexcept
{
    return NpyDtype::UINT16;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::int32_t>() noexcept
{
    return NpyDtype::INT32;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::uint32_t>() noexcept
{
    return NpyDtype::UINT32;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::int64_t>() noexcept
{
    return NpyDtype::INT64;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<std::uint64_t>() noexcept
{
    return NpyDtype::UINT64;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<float>() noexcept
{
    return NpyDtype::FLOAT32;
}

template <>
[[nodiscard]] inline NpyDtype npy_dtype_of<double>() noexcept
{
    return NpyDtype::FLOAT64;
}

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASNPYIO_H_
