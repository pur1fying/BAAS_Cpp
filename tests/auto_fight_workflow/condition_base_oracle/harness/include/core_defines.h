#pragma once
#include <stdexcept>
#define BAAS_NAMESPACE_BEGIN namespace baas {
#define BAAS_NAMESPACE_END }
namespace baas {
class ValueError : public std::runtime_error { using std::runtime_error::runtime_error; };
class TypeError : public std::runtime_error { using std::runtime_error::runtime_error; };
class RuntimeError : public std::runtime_error { using std::runtime_error::runtime_error; };
class PathError : public std::runtime_error { using std::runtime_error::runtime_error; };
}
