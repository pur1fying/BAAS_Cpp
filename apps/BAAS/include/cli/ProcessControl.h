#ifndef BAAS_CPP_CLI_PROCESSCONTROL_H_
#define BAAS_CPP_CLI_PROCESSCONTROL_H_

#include <memory>
#include <stop_token>
#include <string>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class ProcessControl {
public:
    explicit ProcessControl(int parent_pid);
    ~ProcessControl();

    bool next_line(std::string& line);
    void wait(std::stop_token cancelled = {});
    bool stopping() const;

private:
    struct State;
    std::unique_ptr<State> state_;
    bool read_line(std::string& line, std::stop_token cancelled, bool protocol);
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_PROCESSCONTROL_H_
