#include "utils/BAASNpyIO.h"

#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <limits>
#include <regex>
#include <sstream>

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

namespace {

static_assert(std::endian::native == std::endian::little, "BAASNpyIO requires a little-endian host.");

constexpr std::array<std::uint8_t, 6> kNpyMagic = {0x93, 'N', 'U', 'M', 'P', 'Y'};
constexpr std::size_t kHeaderAlign = 64;

[[nodiscard]] std::size_t checked_element_count(const std::vector<std::size_t>& shape)
{
    if (shape.empty()) {
        return 1;
    }
    std::size_t total = 1;
    for (const std::size_t dim : shape) {
        if (dim == 0) {
            return 0;
        }
        if (total > (std::numeric_limits<std::size_t>::max)() / dim) {
            throw ValueError("BAASNpyIO: shape element count overflow.");
        }
        total *= dim;
    }
    return total;
}

[[nodiscard]] std::string format_shape_tuple(const std::vector<std::size_t>& shape)
{
    std::ostringstream oss;
    oss << '(';
    for (std::size_t i = 0; i < shape.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << shape[i];
    }
    if (shape.size() == 1) {
        oss << ',';
    }
    oss << ')';
    return oss.str();
}

void write_all_or_throw(
        std::ofstream& ofs,
        const std::uint8_t* ptr,
        std::size_t byte_count,
        const std::filesystem::path& path
)
{
    if (byte_count == 0) {
        return;
    }
    ofs.write(reinterpret_cast<const char*>(ptr), static_cast<std::streamsize>(byte_count));
    if (!ofs.good()) {
        throw PathError("BAASNpyIO: failed to write file: " + path.string());
    }
}

void atomic_replace_file(
        const std::filesystem::path& tmp_path,
        const std::filesystem::path& dst_path
)
{
    std::error_code ec;
    std::filesystem::rename(tmp_path, dst_path, ec);
    if (!ec) {
        return;
    }
    // On Windows, rename fails if destination exists; remove destination then retry.
    std::filesystem::remove(dst_path, ec);
    ec.clear();
    std::filesystem::rename(tmp_path, dst_path, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        throw PathError("BAASNpyIO: atomic replace failed for " + dst_path.string() + ": " + ec.message());
    }
}

} // namespace

std::size_t NpyArray::element_count() const noexcept
{
    if (shape.empty()) {
        return 1;
    }
    std::size_t total = 1;
    for (const std::size_t dim : shape) {
        total *= dim;
    }
    return total;
}

std::size_t NpyArray::element_size() const noexcept
{
    return BAASNpyIO::dtype_size(dtype);
}

std::string BAASNpyIO::dtype_to_descr(NpyDtype dtype)
{
    switch (dtype) {
        case NpyDtype::INT8:
            return "|i1";
        case NpyDtype::UINT8:
            return "|u1";
        case NpyDtype::INT16:
            return "<i2";
        case NpyDtype::UINT16:
            return "<u2";
        case NpyDtype::INT32:
            return "<i4";
        case NpyDtype::UINT32:
            return "<u4";
        case NpyDtype::INT64:
            return "<i8";
        case NpyDtype::UINT64:
            return "<u8";
        case NpyDtype::FLOAT32:
            return "<f4";
        case NpyDtype::FLOAT64:
            return "<f8";
    }
    throw ValueError("BAASNpyIO: unsupported NpyDtype.");
}

NpyDtype BAASNpyIO::descr_to_dtype(const std::string& descr)
{
    if (descr == "|i1" || descr == "<i1") {
        return NpyDtype::INT8;
    }
    if (descr == "|u1" || descr == "<u1") {
        return NpyDtype::UINT8;
    }
    if (descr == "<i2") {
        return NpyDtype::INT16;
    }
    if (descr == "<u2") {
        return NpyDtype::UINT16;
    }
    if (descr == "<i4") {
        return NpyDtype::INT32;
    }
    if (descr == "<u4") {
        return NpyDtype::UINT32;
    }
    if (descr == "<i8") {
        return NpyDtype::INT64;
    }
    if (descr == "<u8") {
        return NpyDtype::UINT64;
    }
    if (descr == "<f4") {
        return NpyDtype::FLOAT32;
    }
    if (descr == "<f8") {
        return NpyDtype::FLOAT64;
    }
    throw ValueError("BAASNpyIO: unsupported or non-little-endian dtype descr: " + descr);
}

std::size_t BAASNpyIO::dtype_size(NpyDtype dtype) noexcept
{
    switch (dtype) {
        case NpyDtype::INT8:
        case NpyDtype::UINT8:
            return 1;
        case NpyDtype::INT16:
        case NpyDtype::UINT16:
            return 2;
        case NpyDtype::INT32:
        case NpyDtype::UINT32:
        case NpyDtype::FLOAT32:
            return 4;
        case NpyDtype::INT64:
        case NpyDtype::UINT64:
        case NpyDtype::FLOAT64:
            return 8;
    }
    return 0;
}

void BAASNpyIO::write_raw(
        const std::filesystem::path& path,
        NpyDtype dtype,
        const std::vector<std::size_t>& shape,
        const std::vector<std::uint8_t>& raw_bytes
)
{
    const std::size_t count = checked_element_count(shape);
    const std::size_t elem_bytes = dtype_size(dtype);
    if (count > 0 && elem_bytes > (std::numeric_limits<std::size_t>::max)() / count) {
        throw ValueError("BAASNpyIO: byte count overflow.");
    }
    const std::size_t expected_bytes = count * elem_bytes;
    if (raw_bytes.size() != expected_bytes) {
        throw ValueError(
                "BAASNpyIO: payload size mismatch, expected " +
                std::to_string(expected_bytes) +
                " bytes but got " +
                std::to_string(raw_bytes.size())
        );
    }

    std::string header = "{'descr': '" + dtype_to_descr(dtype) +
            "', 'fortran_order': False, 'shape': " + format_shape_tuple(shape) + ", }";
    constexpr std::size_t kPreambleLen = 10; // 6 magic + 2 version + 2 uint16 header_len
    const std::size_t unpadded = kPreambleLen + header.size() + 1; // +1 for trailing '\n'
    const std::size_t pad = (kHeaderAlign - (unpadded % kHeaderAlign)) % kHeaderAlign;
    header.append(pad, ' ');
    header.push_back('\n');

    if (header.size() > (std::numeric_limits<std::uint16_t>::max)()) {
        throw ValueError("BAASNpyIO: header exceeds NPY v1.0 64 KiB limit.");
    }

    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }

    const std::filesystem::path tmp_path = path.string() + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            throw PathError("BAASNpyIO: failed to open temp file for writing: " + tmp_path.string());
        }

        std::array<std::uint8_t, kPreambleLen> preamble{};
        std::memcpy(preamble.data(), kNpyMagic.data(), kNpyMagic.size());
        preamble[6] = 1; // major version 1
        preamble[7] = 0; // minor version 0
        const auto header_len = static_cast<std::uint16_t>(header.size());
        preamble[8] = static_cast<std::uint8_t>(header_len & 0xFFu);
        preamble[9] = static_cast<std::uint8_t>((header_len >> 8u) & 0xFFu);

        write_all_or_throw(ofs, preamble.data(), preamble.size(), tmp_path);
        write_all_or_throw(
                ofs,
                reinterpret_cast<const std::uint8_t*>(header.data()),
                header.size(),
                tmp_path
        );
        write_all_or_throw(ofs, raw_bytes.data(), raw_bytes.size(), tmp_path);
        ofs.flush();
        if (!ofs.good()) {
            throw PathError("BAASNpyIO: failed to flush file: " + tmp_path.string());
        }
    }

    atomic_replace_file(tmp_path, path);
}

NpyArray BAASNpyIO::read_raw(const std::filesystem::path& path)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        throw PathError("BAASNpyIO: failed to open file for reading: " + path.string());
    }

    std::array<std::uint8_t, 8> prefix{};
    ifs.read(reinterpret_cast<char*>(prefix.data()), static_cast<std::streamsize>(prefix.size()));
    if (!ifs.good() || std::memcmp(prefix.data(), kNpyMagic.data(), kNpyMagic.size()) != 0) {
        throw ValueError("BAASNpyIO: invalid NPY magic in " + path.string());
    }

    const std::uint8_t major = prefix[6];
    const std::uint8_t minor = prefix[7];
    std::uint32_t header_len = 0;
    if (major == 1 && minor == 0) {
        std::array<std::uint8_t, 2> len_bytes{};
        ifs.read(reinterpret_cast<char*>(len_bytes.data()), 2);
        if (!ifs.good()) {
            throw ValueError("BAASNpyIO: truncated v1.0 header length in " + path.string());
        }
        header_len = static_cast<std::uint32_t>(len_bytes[0]) |
                (static_cast<std::uint32_t>(len_bytes[1]) << 8u);
    } else if (major == 2 && minor == 0) {
        std::array<std::uint8_t, 4> len_bytes{};
        ifs.read(reinterpret_cast<char*>(len_bytes.data()), 4);
        if (!ifs.good()) {
            throw ValueError("BAASNpyIO: truncated v2.0 header length in " + path.string());
        }
        header_len = static_cast<std::uint32_t>(len_bytes[0]) |
                (static_cast<std::uint32_t>(len_bytes[1]) << 8u) |
                (static_cast<std::uint32_t>(len_bytes[2]) << 16u) |
                (static_cast<std::uint32_t>(len_bytes[3]) << 24u);
    } else {
        throw ValueError("BAASNpyIO: unsupported NPY version in " + path.string());
    }

    std::string header(header_len, '\0');
    ifs.read(header.data(), static_cast<std::streamsize>(header_len));
    if (!ifs.good()) {
        throw ValueError("BAASNpyIO: truncated NPY header in " + path.string());
    }

    std::smatch descr_match;
    const std::regex descr_re(R"('descr'\s*:\s*'([^']+)')");
    if (!std::regex_search(header, descr_match, descr_re)) {
        throw ValueError("BAASNpyIO: missing descr in header of " + path.string());
    }

    std::smatch fortran_match;
    const std::regex fortran_re(R"('fortran_order'\s*:\s*(True|False))");
    if (!std::regex_search(header, fortran_match, fortran_re)) {
        throw ValueError("BAASNpyIO: missing fortran_order in header of " + path.string());
    }
    if (fortran_match[1].str() != "False") {
        throw ValueError("BAASNpyIO: Fortran-order arrays are not supported: " + path.string());
    }

    std::smatch shape_match;
    const std::regex shape_re(R"('shape'\s*:\s*\(([^)]*)\))");
    if (!std::regex_search(header, shape_match, shape_re)) {
        throw ValueError("BAASNpyIO: missing shape in header of " + path.string());
    }

    NpyArray result;
    result.dtype = descr_to_dtype(descr_match[1].str());

    const std::string shape_body = shape_match[1].str();
    const std::regex num_re(R"(\d+)");
    auto it = std::sregex_iterator(shape_body.begin(), shape_body.end(), num_re);
    const auto end = std::sregex_iterator();
    for (; it != end; ++it) {
        result.shape.push_back(static_cast<std::size_t>(std::stoull(it->str())));
    }

    const std::size_t count = checked_element_count(result.shape);
    const std::size_t elem_bytes = dtype_size(result.dtype);
    if (count > 0 && elem_bytes > (std::numeric_limits<std::size_t>::max)() / count) {
        throw ValueError("BAASNpyIO: payload size overflow in " + path.string());
    }
    const std::size_t expected_bytes = count * elem_bytes;

    result.data.resize(expected_bytes);
    if (expected_bytes > 0) {
        ifs.read(reinterpret_cast<char*>(result.data.data()), static_cast<std::streamsize>(expected_bytes));
        if (!ifs.good() || static_cast<std::size_t>(ifs.gcount()) != expected_bytes) {
            throw ValueError("BAASNpyIO: truncated payload in " + path.string());
        }
    }

    return result;
}

template <typename T>
void BAASNpyIO::write_typed(
        const std::filesystem::path& path,
        const std::vector<std::size_t>& shape,
        const std::vector<T>& values
)
{
    const std::size_t expected = checked_element_count(shape);
    if (values.size() != expected) {
        throw ValueError(
                "BAASNpyIO::write_typed: element count mismatch, expected " +
                std::to_string(expected) +
                " but got " +
                std::to_string(values.size())
        );
    }
    std::vector<std::uint8_t> raw(values.size() * sizeof(T));
    if (!raw.empty()) {
        std::memcpy(raw.data(), values.data(), raw.size());
    }
    write_raw(path, npy_dtype_of<T>(), shape, raw);
}

template <typename T>
std::vector<T> BAASNpyIO::read_typed(
        const std::filesystem::path& path,
        std::vector<std::size_t>& out_shape
)
{
    const NpyArray arr = read_raw(path);
    const NpyDtype expected_dtype = npy_dtype_of<T>();
    if (arr.dtype != expected_dtype) {
        throw ValueError(
                "BAASNpyIO::read_typed: dtype mismatch in " + path.string() +
                ", expected " + dtype_to_descr(expected_dtype) +
                " but got " + dtype_to_descr(arr.dtype)
        );
    }
    out_shape = arr.shape;
    std::vector<T> out(arr.element_count());
    if (!arr.data.empty()) {
        std::memcpy(out.data(), arr.data.data(), arr.data.size());
    }
    return out;
}

template void BAASNpyIO::write_typed<std::int8_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::int8_t>&);
template void BAASNpyIO::write_typed<std::uint8_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::uint8_t>&);
template void BAASNpyIO::write_typed<std::int16_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::int16_t>&);
template void BAASNpyIO::write_typed<std::uint16_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::uint16_t>&);
template void BAASNpyIO::write_typed<std::int32_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::int32_t>&);
template void BAASNpyIO::write_typed<std::uint32_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::uint32_t>&);
template void BAASNpyIO::write_typed<std::int64_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::int64_t>&);
template void BAASNpyIO::write_typed<std::uint64_t>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<std::uint64_t>&);
template void BAASNpyIO::write_typed<float>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<float>&);
template void BAASNpyIO::write_typed<double>(const std::filesystem::path&, const std::vector<std::size_t>&, const std::vector<double>&);

template std::vector<std::int8_t> BAASNpyIO::read_typed<std::int8_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<std::uint8_t> BAASNpyIO::read_typed<std::uint8_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<std::int16_t> BAASNpyIO::read_typed<std::int16_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<std::uint16_t> BAASNpyIO::read_typed<std::uint16_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<std::int32_t> BAASNpyIO::read_typed<std::int32_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<std::uint32_t> BAASNpyIO::read_typed<std::uint32_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<std::int64_t> BAASNpyIO::read_typed<std::int64_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<std::uint64_t> BAASNpyIO::read_typed<std::uint64_t>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<float> BAASNpyIO::read_typed<float>(const std::filesystem::path&, std::vector<std::size_t>&);
template std::vector<double> BAASNpyIO::read_typed<double>(const std::filesystem::path&, std::vector<std::size_t>&);

BAAS_NAMESPACE_END
