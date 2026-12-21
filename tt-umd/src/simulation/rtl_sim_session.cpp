// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/simulation/rtl_sim_session.hpp"

#include <fcntl.h>
#include <fmt/format.h>
#include <nng/nng.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "simulation/rtl_sim_channel.hpp"
#include "simulation_device_generated.h"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

constexpr std::chrono::milliseconds LAUNCHER_CHECK_INTERVAL{1000};

// How long run.sh gets to wind down after SIGTERM, such as cancelling its CI pipeline, before SIGKILL.
constexpr std::chrono::seconds LAUNCHER_STOP_GRACE{30};

// The message that tells the supervisor the run ended cleanly.
constexpr std::string_view CLEAN_END = "clean\n";

// Runs run.sh ($1) and exits with its status. The supervisor's fd 3 is one end of a socket whose other
// end only this process holds, so the kernel closes it however this process ends. If it closes without
// the clean end message, nothing will tell the simulator to exit, so the supervisor stops run.sh's whole
// process group: SIGTERM, then SIGKILL once run.sh has ended or $2 seconds later.
// run.sh runs in the foreground, since a non-interactive shell starts a background job with SIGINT and
// SIGQUIT ignored. The shell catches SIGTERM, rather than ignoring it, to outlive the group's SIGTERM
// and keep waiting for run.sh, which still starts with SIGTERM at its default.
constexpr const char *SUPERVISOR_SCRIPT = R"(
trap : TERM
(
    read -r end <&3
    [ "$end" = clean ] && exit 0
    trap '' TERM
    kill -s TERM -- -$$
    waited=0
    while [ "$waited" -lt "$2" ] && kill -0 $$ 2>/dev/null; do
        sleep 1
        waited=$((waited + 1))
    done
    kill -s KILL -- -$$
) &
watcher=$!
exec 3<&-
"$1" 3<&-
status=$?
kill "$watcher" 2>/dev/null
exit "$status"
)";

struct Supervisor {
    pid_t pid;
    // This process's end of the supervisor's fd 3.
    int fd;
};

Supervisor spawn_supervised_simulator(const std::filesystem::path &simulator_directory) {
    const std::string run_script = simulator_directory / "run.sh";
    UMD_ASSERT(
        std::filesystem::exists(run_script),
        error::RuntimeError,
        fmt::format("Simulator binary not found at: {}", run_script));

    // Close-on-exec, so this process's end reaches no other child; the supervisor's end is handed over
    // as fd 3, which is why it must survive exec.
    int ends[2];
    UMD_ASSERT(
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0,
        error::RuntimeError,
        fmt::format("Failed to create the simulator supervisor socket: {}", std::strerror(errno)));
    const int supervisor_end = ends[1];
    fcntl(supervisor_end, F_SETFD, 0);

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
    if (rv == 0 && supervisor_end != 3) {
        rv = posix_spawn_file_actions_adddup2(&file_actions, supervisor_end, 3);
        if (rv == 0) {
            rv = posix_spawn_file_actions_addclose(&file_actions, supervisor_end);
        }
    }
    // A session of its own, so signals sent to UMD's process group, like a terminal's Ctrl+C, don't
    // reach the simulator, and the supervisor's process group holds only run.sh and what it starts. An
    // empty signal mask and default dispositions, so the simulator doesn't inherit signals that UMD's
    // host application blocks or ignores, like SIGPIPE under Python.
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
    std::string shell = "/bin/sh";
    std::string option = "-c";
    std::string script = SUPERVISOR_SCRIPT;
    std::string name = "tt-umd-simulator-supervisor";
    std::string run_script_arg = run_script;
    std::string grace = std::to_string(LAUNCHER_STOP_GRACE.count());
    char *const argv[] = {
        shell.data(), option.data(), script.data(), name.data(), run_script_arg.data(), grace.data(), nullptr};
    pid_t pid = 0;
    if (rv == 0) {
        rv = posix_spawn(&pid, shell.c_str(), &file_actions, &attributes, argv, environ);
    }
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&file_actions);
    close(supervisor_end);
    if (rv != 0) {
        close(ends[0]);
    }
    UMD_ASSERT(rv == 0, error::RuntimeError, fmt::format("Failed to spawn simulator process: {}", std::strerror(rv)));
    log_info(tt::LogEmulationDriver, "Simulator process spawned with PID: {}", pid);
    return {pid, ends[0]};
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

RtlSimSession::~RtlSimSession() {
    if (supervisor_fd_ < 0) {
        return;
    }
    // A run whose devices all told the simulator to exit ends by itself; any other end has the
    // supervisor stop run.sh.
    const bool clean =
        std::all_of(channels_.begin(), channels_.end(), [](const auto &channel) { return channel->sent_exit(); });
    if (clean) {
        ::send(supervisor_fd_, CLEAN_END.data(), CLEAN_END.size(), MSG_NOSIGNAL);
    }
    ::close(supervisor_fd_);
    if (supervisor_pid_ == 0) {
        return;
    }
    // Reap the supervisor whenever it ends, rather than block here while run.sh winds down.
    try {
        std::thread([pid = supervisor_pid_] { waitpid(pid, nullptr, 0); }).detach();
    } catch (const std::system_error &e) {
        log_debug(
            tt::LogEmulationDriver,
            "Simulator supervisor {} left unreaped, no thread to wait for it: {}",
            supervisor_pid_,
            e.what());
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
        const Supervisor supervisor = spawn_supervised_simulator(simulator_directory_);
        supervisor_pid_ = supervisor.pid;
        supervisor_fd_ = supervisor.fd;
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
            if (buf_size == 0 && supervisor_pid_ != 0) {
                const std::optional<std::string> ended = launcher_end(supervisor_pid_);
                if (ended.has_value()) {
                    // Reaped, so its pid may already belong to another process.
                    supervisor_pid_ = 0;
                }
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
