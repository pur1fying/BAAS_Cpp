#include "cli/ProcessControl.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

BAAS_NAMESPACE_BEGIN

namespace {

std::atomic<bool> interrupted = false;

void stop_signal(int)
{
    interrupted.store(true);
}

#ifdef _WIN32
BOOL WINAPI console_event(DWORD)
{
    stop_signal(0);
    return TRUE;
}
#endif

} // namespace

struct ProcessControl::State {
#ifdef _WIN32
    std::unique_ptr<void, decltype(&CloseHandle)> process{nullptr, CloseHandle};
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
#else
    int parent = 0;
#endif
    bool pipe = false;
    bool eof = false;
    std::string buffered;
};

ProcessControl::ProcessControl(int parent_pid)
    : state_(std::make_unique<State>())
{
#ifdef _WIN32
    if (parent_pid) {
        state_->process.reset(OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(parent_pid)));
        if (!state_->process || WaitForSingleObject(state_->process.get(), 0) != WAIT_TIMEOUT) {
            throw std::runtime_error("Parent unavailable");
        }
    }
    state_->pipe = GetFileType(state_->input) == FILE_TYPE_PIPE;
    SetConsoleCtrlHandler(console_event, TRUE);
#else
    if (parent_pid && getppid() != parent_pid) {
        throw std::runtime_error("Parent unavailable");
    }
    state_->parent = parent_pid;
    struct stat status{};
    state_->pipe = fstat(STDIN_FILENO, &status) == 0 && S_ISFIFO(status.st_mode);
#endif
    std::signal(SIGINT, stop_signal);
    std::signal(SIGTERM, stop_signal);
}

ProcessControl::~ProcessControl()
{
#ifdef _WIN32
    SetConsoleCtrlHandler(console_event, FALSE);
#endif
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
}

bool ProcessControl::stopping() const
{
    if (interrupted) {
        return true;
    }
#ifdef _WIN32
    return state_->process && WaitForSingleObject(state_->process.get(), 0) != WAIT_TIMEOUT;
#else
    return state_->parent && getppid() != state_->parent;
#endif
}

bool ProcessControl::next_line(std::string& line)
{
    return read_line(line, {}, true);
}

bool ProcessControl::read_line(std::string& line, std::stop_token cancelled, bool protocol)
{
    if (!state_->pipe && protocol) {
        return static_cast<bool>(std::getline(std::cin, line));
    }
    std::array<char, 4096> chunk{};
    while (!cancelled.stop_requested() && !stopping()) {
        const auto newline = state_->buffered.find('\n');
        if (newline != std::string::npos || state_->eof) {
            if (state_->buffered.empty()) {
                return false;
            }
            line = state_->buffered.substr(0, newline);
            state_->buffered.erase(0, newline == std::string::npos ? newline : newline + 1);
            return true;
        }
#ifdef _WIN32
        DWORD available = 0;
        if (state_->pipe && !PeekNamedPipe(state_->input, nullptr, 0, nullptr, &available, nullptr)) {
            state_->eof = true;
            continue;
        }
        if (!available) {
            if (state_->process) {
                if (WaitForSingleObject(state_->process.get(), 25) != WAIT_TIMEOUT) {
                    return false;
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            continue;
        }
        DWORD count = 0;
        if (!ReadFile(state_->input, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr)) {
            state_->eof = true;
            continue;
        }
#else
        pollfd input{state_->pipe ? STDIN_FILENO : -1, POLLIN, 0};
        const auto events = poll(&input, 1, 25);
        if (events < 0 && errno != EINTR) {
            return false;
        }
        if (events <= 0) {
            continue;
        }
        const auto count = read(STDIN_FILENO, chunk.data(), chunk.size());
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
#endif
        state_->eof = count == 0;
        state_->buffered.append(chunk.data(), count);
        if (state_->buffered.size() > (protocol ? 32 * 1024 * 1024 : 65536)) {
            return false;
        }
    }
    return false;
}

void ProcessControl::wait(std::stop_token cancelled)
{
    std::string line;
    while (read_line(line, cancelled, false)) {
        const auto start = line.find_first_not_of(" \t\r");
        if (start != std::string::npos) {
            const auto command = line.substr(start, line.find_last_not_of(" \t\r") - start + 1);
            if (command == "exit" || command == "stop" || command == "{\"cmd\":\"stop\"}") {
                return;
            }
        }
    }
}

BAAS_NAMESPACE_END
