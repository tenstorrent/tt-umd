// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/simulation/rtl_sim_session.hpp"

#include <fcntl.h>
#include <fmt/format.h>
#include <nng/nng.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <set>
#include <system_error>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "simulation/rtl_sim_channel.hpp"
#include "simulation_device_generated.h"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

constexpr std::chrono::milliseconds LAUNCHER_CHECK_INTERVAL{1000};

pid_t spawn_simulator(const std::filesystem::path &simulator_directory) {
    std::string run_script = simulator_directory / "run.sh";
    UMD_ASSERT(
        std::filesystem::exists(run_script),
        error::RuntimeError,
        fmt::format("Simulator binary not found at: {}", run_script));

    posix_spawn_file_actions_t file_actions;
    posix_spawn_file_actions_init(&file_actions);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    sigset_t no_signals;
    sigemptyset(&no_signals);
    sigset_t all_signals;
    sigfillset(&all_signals);

    // Each step runs only if the ones before it succeeded, so the simulator never starts without its
    // full setup and the cleanup below runs on every path.
    int rv = posix_spawn_file_actions_addopen(&file_actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    // A session of its own, so signals sent to UMD's process group, like a terminal's Ctrl+C, don't
    // reach the simulator. An empty signal mask and default dispositions, so the simulator doesn't
    // inherit signals that UMD's host application blocks or ignores, like SIGPIPE under Python.
    if (rv == 0) {
        rv = posix_spawnattr_setflags(
            &attributes, static_cast<short>(POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF));
    }
    if (rv == 0) {
        rv = posix_spawnattr_setsigmask(&attributes, &no_signals);
    }
    if (rv == 0) {
        rv = posix_spawnattr_setsigdefault(&attributes, &all_signals);
    }
    char *const argv[] = {run_script.data(), nullptr};
    pid_t pid = 0;
    if (rv == 0) {
        rv = posix_spawn(&pid, run_script.c_str(), &file_actions, &attributes, argv, environ);
    }
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&file_actions);
    UMD_ASSERT(rv == 0, error::RuntimeError, fmt::format("Failed to spawn simulator process: {}", std::strerror(rv)));
    log_info(tt::LogEmulationDriver, "Simulator process spawned with PID: {}", pid);
    return pid;
}

// How the launcher @p pid ended, reaping it; nullopt while it still runs.
std::optional<std::string> launcher_end(pid_t pid) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) != pid) {
        return std::nullopt;
    }
    if (WIFSIGNALED(status)) {
        return fmt::format("was killed by signal {}", WTERMSIG(status));
    }
    return fmt::format("exited with status {}", WEXITSTATUS(status));
}

}  // namespace

RtlSimSession::RtlSimSession(
    const std::filesystem::path &simulator_directory, const std::vector<std::string> &sockets, bool launch_simulator) :
    simulator_directory_(simulator_directory), launch_simulator_(launch_simulator) {
    // Each name is a process-wide NNG_SOCKET_ADDR_<name> variable, so a repeated one would leave a
    // listener nobody can reach.
    UMD_ASSERT(
        std::set<std::string>(sockets.begin(), sockets.end()).size() == sockets.size(),
        error::RuntimeError,
        "RtlSimSession socket names must be distinct.");
    for (const std::string &name : sockets) {
        add_socket(name);
    }
}

size_t RtlSimSession::add_socket(const std::string &name) {
    const auto it = std::find(sockets_.begin(), sockets_.end(), name);
    if (it != sockets_.end()) {
        return static_cast<size_t>(it - sockets_.begin());
    }
    UMD_ASSERT(!started_, error::RuntimeError, fmt::format("Socket '{}' added after the session started.", name));
    sockets_.push_back(name);
    hosts_.push_back(std::make_unique<SimulationHost>());
    channels_.push_back(std::make_shared<RtlSimChannel>(*hosts_.back()));
    return sockets_.size() - 1;
}

std::chrono::milliseconds RtlSimSession::get_ack_timeout(std::optional<std::chrono::milliseconds> ack_timeout) {
    if (ack_timeout.has_value()) {
        return *ack_timeout;
    }
    constexpr const char *variable = "TT_UMD_RTL_SIM_ACK_TIMEOUT_S";
    const char *value = std::getenv(variable);
    if (value == nullptr) {
        return timeout::RTL_SIM_ACK_TIMEOUT;
    }
    const char *value_end = value + std::strlen(value);
    int seconds = 0;
    const auto [parsed_end, parse_error] = std::from_chars(value, value_end, seconds);
    if (parse_error != std::errc() || parsed_end != value_end || seconds <= 0) {
        log_warning(
            tt::LogEmulationDriver,
            "{} must be a positive whole number of seconds, not '{}'; using the default of {} s.",
            variable,
            value,
            std::chrono::seconds(timeout::RTL_SIM_ACK_TIMEOUT).count());
        return timeout::RTL_SIM_ACK_TIMEOUT;
    }
    return std::chrono::seconds(seconds);
}

void RtlSimSession::start(std::optional<std::chrono::milliseconds> ack_timeout) {
    UMD_ASSERT(!started_, error::RuntimeError, "RtlSimSession::start() called twice.");
    UMD_ASSERT(!sockets_.empty(), error::RuntimeError, "RtlSimSession has no socket to serve.");
    // NNG takes the timeout as an int of milliseconds.
    const int timeout_ms = static_cast<int>(std::clamp<std::chrono::milliseconds::rep>(
        get_ack_timeout(ack_timeout).count(), 0, std::numeric_limits<int>::max()));
    started_ = true;
    for (size_t i = 0; i < sockets_.size(); i++) {
        hosts_[i]->init(sockets_[i]);
    }

    if (launch_simulator_) {
        launcher_pid_ = spawn_simulator(simulator_directory_);
    }

    for (auto &host : hosts_) {
        host->start_host();
    }

    for (size_t i = 0; i < sockets_.size(); i++) {
        log_info(
            tt::LogEmulationDriver,
            "Waiting for ack msg from remote on socket '{}' (up to {} ms)...",
            sockets_[i],
            timeout_ms);
        void *buf_ptr = nullptr;
        size_t buf_size = 0;
        // Wait in short steps to check on the launcher in between: a launcher that ended means the
        // simulator will never ack, so the start fails right away rather than at the ack timeout.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (buf_size == 0) {
            // Read the clock once per step, so the step can't come out negative: NNG takes -1 and -2 as
            // no timeout.
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (remaining <= std::chrono::milliseconds::zero()) {
                break;
            }
            const auto step = std::min(LAUNCHER_CHECK_INTERVAL, remaining);
            buf_size = hosts_[i]->recv_from_device(&buf_ptr, static_cast<int>(step.count()));
            if (buf_size == 0 && launcher_pid_ != 0) {
                const std::optional<std::string> ended = launcher_end(launcher_pid_);
                UMD_ASSERT(
                    !ended.has_value(),
                    error::RuntimeError,
                    fmt::format(
                        "Simulator launcher {} {} before the simulator acked on socket '{}'; check the "
                        "simulator log.",
                        (simulator_directory_ / "run.sh").string(),
                        ended.value_or(""),
                        sockets_[i]));
            }
        }
        UMD_ASSERT(
            buf_size != 0,
            error::RuntimeError,
            fmt::format(
                "No ack from remote on socket '{}' (timed out after {} ms, or the receive failed); check the "
                "simulator log.",
                sockets_[i],
                timeout_ms));
        const bool is_ack = GetDeviceRequestResponse(buf_ptr)->command() == DEVICE_COMMAND_EXIT;
        nng_free(buf_ptr, buf_size);
        UMD_ASSERT(
            is_ack,
            error::RuntimeError,
            fmt::format("Did not receive expected ack from remote on socket '{}'.", sockets_[i]));
    }

    for (auto &channel : channels_) {
        channel->start();
    }
}

size_t RtlSimSession::get_num_sockets() const { return sockets_.size(); }

SimulationHost &RtlSimSession::get_host(size_t socket) {
    UMD_ASSERT(started_, error::RuntimeError, "RtlSimSession::get_host() before start().");
    return *hosts_.at(socket);
}

std::shared_ptr<RtlSimChannel> RtlSimSession::get_channel(size_t socket) { return channels_.at(socket); }

RtlSimSocket::RtlSimSocket(std::shared_ptr<RtlSimSession> session, size_t socket) :
    session_(std::move(session)), socket_(socket) {
    UMD_ASSERT(session_ != nullptr, error::RuntimeError, "RtlSimSocket needs a session.");
    UMD_ASSERT(
        socket_ < session_->get_num_sockets(),
        error::RuntimeError,
        fmt::format("RtlSimSocket {} is out of range; the session has {}.", socket_, session_->get_num_sockets()));
}

RtlSimSocket::RtlSimSocket(const std::shared_ptr<RtlSimSession> &session, const std::string &name) :
    RtlSimSocket(session, session != nullptr ? session->add_socket(name) : 0) {}

SimulationHost &RtlSimSocket::get_host() const { return session_->get_host(socket_); }

std::shared_ptr<RtlSimChannel> RtlSimSocket::get_channel() const { return session_->get_channel(socket_); }

}  // namespace tt::umd
