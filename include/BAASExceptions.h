#ifndef BAAS_CPP_BAASEXCEPTIONS_H_
#define BAAS_CPP_BAASEXCEPTIONS_H_

#include <stdexcept>
#include <string>
#include <utility>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASException : public std::runtime_error {
public:
    explicit BAASException(std::string msg)
        : std::runtime_error(msg),
          message_(std::move(msg))
    {
    }

    ~BAASException() noexcept override = default;

    [[nodiscard]] const char* what() const noexcept override
    {
        return message_.c_str();
    }

private:
    std::string message_;
};

class MissingAssetError : public BAASException {
public:
    explicit MissingAssetError(const std::string& path)
        : BAASException("Missing YOLO model: " + path)
    {
    }
};

// Invalid value supplied by user or external input.
class ValueError : public BAASException {
public:
    explicit ValueError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

// Type mismatch in network payload or configuration value.
class TypeError : public BAASException {
public:
    explicit TypeError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

// Missing or invalid configuration key.
class KeyError : public BAASException {
public:
    explicit KeyError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

class RuntimeError : public BAASException {
public:
    explicit RuntimeError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

class ConnectionError : public BAASException {
public:
    explicit ConnectionError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

// Missing or invalid filesystem path.
class PathError : public BAASException {
public:
    explicit PathError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

// Unrecoverable automation condition requiring user intervention.
class RequestHumanTakeOver : public BAASException {
public:
    explicit RequestHumanTakeOver(const std::string& msg)
        : BAASException(msg)
    {
    }
};

class EmulatorNotRunningError : public BAASException {
public:
    explicit EmulatorNotRunningError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

// Execution stopped intentionally via cancellation flag.
class HumanTakeOverError : public BAASException {
public:
    explicit HumanTakeOverError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

// Host-initiated run cancellation inheriting HumanTakeOverError so legacy action handlers never swallow stops.
class BAASRunCancelledError : public HumanTakeOverError {
public:
    explicit BAASRunCancelledError(const std::string& msg = "Run cancelled")
        : HumanTakeOverError(msg)
    {
    }
};

class GameStuckError : public BAASException {
public:
    explicit GameStuckError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

class TooManyClicksAtOnePlaceError : public BAASException {
public:
    explicit TooManyClicksAtOnePlaceError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

class TooManyClicksBetweenTwoClicksError : public BAASException {
public:
    explicit TooManyClicksBetweenTwoClicksError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAASEXCEPTIONS_H_
