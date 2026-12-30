// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// sim_server: run and manage long-running simulation hosts, so other UMD processes can attach to a
// simulation as clients over its per-chip socket.
//
//   sim_server start [-d] <simulator.so | rtl-dir>  -- serve a simulation until stopped; -d detaches
//                                                      it and returns once it is serving.
//   sim_server list                                 -- show the open servers and their chips.
//   sim_server kill <server>                        -- ask a server to shut down, over its socket.
//   sim_server prune                                -- remove the directories of servers that are gone.
//
// A server, and its sockets, are private to the user that started it: list, kill and prune see only
// that user's servers. kill goes over the socket rather than by signal because a server is known by
// its directory, not by a pid.

#include <fcntl.h>
#include <fmt/format.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cxxopts.hpp>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/simulation_connector.hpp"
#include "tt-umd/simulation/simulation_device_identity.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"

using namespace tt::umd;

namespace {

// Row layout shared by the `list` header and its rows. Exactly one column is left unbounded, and
// it is the last: a simulator path has no useful upper length, and padding the socket path to a
// width that fits one would wrap every row.
constexpr const char* LIST_ROW = "{:<8} {:<6} {:<18} {:<48} {}\n";

// Raised by a SHUTDOWN request (on a serving thread) or by SIGINT/SIGTERM; polled by cmd_start.
// volatile sig_atomic_t is the only thing a signal handler may touch.
volatile std::sig_atomic_t stop_requested = 0;

void request_stop() { stop_requested = 1; }

// Where a detached host's output goes: one log per server, beside the server directories and named
// after the one it belongs to, so a log can be found from a `list` row and removed with its server.
std::filesystem::path log_path_for(const std::filesystem::path& server_directory) {
    return std::filesystem::temp_directory_path() /
           fmt::format("sim_server-{}.log", server_directory.filename().string());
}

// Which servers are past saving is the connector's judgement, and it clears up after them
// whenever it enumerates; their logs are this tool's own doing, so they go at the same moment.
// One scan yields both halves: taking the live list from a second scan would let a host that
// exited in between be swept by that scan, leaving its log behind with no directory.
SimulationConnector::ServerScan scan_and_clear_up_logs() {
    SimulationConnector::ServerScan scan = SimulationConnector::scan_servers();
    for (const SimulationServerInfo& server : scan.removed) {
        std::error_code ec;
        std::filesystem::remove(log_path_for(server.directory), ec);
    }
    return scan;
}

// Asks the host on this socket who it is, or nothing if it does not answer.
std::optional<SimulationServerDeviceInfo> probe_socket(const std::filesystem::path& socket_path) {
    try {
        SimulationClient client(socket_path);
        return fetch_device_info_from_host(client);  // attaches + GET_DEVICE_INFO
    } catch (const std::exception&) {
        return std::nullopt;  // socket file present, but no live host answering
    }
}

// Points everything the host prints at its own log and detaches stdin, so a detached host neither
// writes to nor reads from the terminal that started it. Line-buffered: a log that only materialises
// when the process exits is no use for diagnosing a host that is stuck.
//
// O_NOFOLLOW, because the log path is derived from the server index and so is predictable, and the
// temp directory it sits in is world-writable: following a symlink planted there would truncate
// whatever it names, with this process's privileges. Owner-only for the same reason. Refusing to
// start beats writing somewhere else.
void redirect_standard_streams(const std::filesystem::path& log) {
    const int null_fd = open("/dev/null", O_RDONLY);
    const int log_fd = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, S_IRUSR | S_IWUSR);
    const bool redirected = null_fd >= 0 && log_fd >= 0 && dup2(null_fd, STDIN_FILENO) >= 0 &&
                            dup2(log_fd, STDOUT_FILENO) >= 0 && dup2(log_fd, STDERR_FILENO) >= 0;
    const int failure = errno;
    close(null_fd);
    close(log_fd);
    if (!redirected) {
        throw std::runtime_error(fmt::format("Could not redirect output to {}: {}", log.string(), strerror(failure)));
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
}

int cmd_start(const std::filesystem::path& simulator_path, bool detach) {
    // Claim the directory up front rather than letting serve() pick one: it names the log, it is
    // reported on stdout in a form a caller can parse (serve() logs it too, but a log line is not an
    // interface), and failing to claim one stays visible in the foreground. A detached host inherits
    // the claim across the fork below and keeps it after this parent returns.
    const std::filesystem::path server_directory = SimulationConnector::allocate_server_directory();

    // Write end of the readiness pipe once detached; -1 while running in the foreground. The child
    // signals through it as soon as the sockets are serving, and its close-on-exit is what tells the
    // parent that a host died on the way up -- so neither side polls, and there is no startup
    // timeout to guess at (an RTL build can take a while to come up, and killing it would be worse
    // than waiting).
    int ready_fd = -1;
    if (detach) {
        const std::filesystem::path log = log_path_for(server_directory);
        int ready_pipe[2];
        if (pipe(ready_pipe) != 0) {
            throw std::runtime_error(fmt::format("Could not create the readiness pipe: {}", strerror(errno)));
        }
        const pid_t pid = fork();
        if (pid < 0) {
            throw std::runtime_error(fmt::format("Could not fork a host process: {}", strerror(errno)));
        }
        if (pid > 0) {
            close(ready_pipe[1]);
            char ready = 0;
            const ssize_t received = read(ready_pipe[0], &ready, 1);
            close(ready_pipe[0]);
            if (received == 1) {
                std::cout << fmt::format(
                    "sim_server up: pid {}, serving {}, log {}\n", pid, server_directory.string(), log.string());
                return 0;
            }
            // Nothing arrived, so the child exited before it served. Reap it and point at the log,
            // which holds whatever it managed to say.
            int status = 0;
            waitpid(pid, &status, 0);
            log_error(tt::LogUMD, "sim_server exited during startup; see {}.", log.string());
            return 1;
        }
        // Child: leave the starting shell's session, so the host survives the terminal closing and
        // is not hit by its Ctrl-C.
        close(ready_pipe[0]);
        setsid();
        redirect_standard_streams(log);
        ready_fd = ready_pipe[1];
    }

    std::signal(SIGINT, [](int) { request_stop(); });
    std::signal(SIGTERM, [](int) { request_stop(); });

    TopologyDiscoveryOptions discovery_options;
    SimulationDiscoveryOptions& simulation = discovery_options.simulation.emplace();
    simulation.simulator_path = simulator_path.string();
    // As for any process sharing an RTL simulator run with others: exactly one of them launches it.
    const char* launch_env = std::getenv("TT_UMD_SIMULATOR_LAUNCH");
    simulation.launch_simulator = launch_env == nullptr || std::string(launch_env) != "0";
    const auto [cluster_descriptor, devices] = TopologyDiscovery::discover(discovery_options);

    // Every chip discovered is served, those reached through another chip included. Declared after the devices, so the
    // server stops before they go.
    std::map<tt::ChipId, TTDevice*> served_devices;
    for (const auto& [chip_id, device] : devices) {
        served_devices.emplace(chip_id, device.get());
    }
    const std::unique_ptr<SimulationConnector::Server> server =
        SimulationConnector::serve(served_devices, *cluster_descriptor, server_directory, request_stop);

    // Printed only once the sockets are actually serving, so a caller can treat this line -- and not
    // the process merely existing -- as the signal that clients may attach.
    std::cout << "server directory: " << server_directory.string() << std::endl;
    if (ready_fd >= 0) {
        constexpr char ready = 1;
        [[maybe_unused]] const ssize_t sent = write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    log_info(tt::LogUMD, "Simulation host up. Stop it with Ctrl-C, SIGTERM, or `sim_server kill`.");
    while (stop_requested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    log_info(tt::LogUMD, "Shutting down; closing client connections.");
    // Teardown removes the server directory, after which no scan will ever sweep this log, and a clean
    // exit leaves nothing in it worth keeping. The log is removed before teardown because the directory
    // still reserves its index until then: afterwards a newly started host can claim the index and open
    // the same log path. The rest of the shutdown output goes to the already open, unlinked file. A host
    // that dies never gets here, so its log stays until its directory is swept.
    if (detach) {
        std::error_code ec;
        std::filesystem::remove(log_path_for(server_directory), ec);
    }
    return 0;  // The server stops before the devices are closed, and the server directory goes with it.
}

int cmd_list() {
    const std::vector<SimulationServerInfo> servers = scan_and_clear_up_logs().live;
    if (servers.empty()) {
        std::cout << "No simulation servers running.\n";
        return 0;
    }
    std::cout << fmt::format(LIST_ROW, "SERVER", "CHIP", "ARCH", "SOCKET", "SIMULATOR");
    for (const SimulationServerInfo& server : servers) {
        // A server that is gone is already left out of the listing, so a directory with no sockets
        // here is a host still coming up. Its directory stands in for the socket it has yet to bind.
        if (server.sockets.empty()) {
            std::cout << fmt::format(LIST_ROW, server.index, "-", "-", server.directory.string(), "-");
            continue;
        }
        for (const auto& [chip_id, socket_path] : server.sockets) {
            // Empty only if the host died between the listing and this probe.
            const std::optional<SimulationServerDeviceInfo> info = probe_socket(socket_path);
            std::cout << fmt::format(
                LIST_ROW,
                server.index,
                chip_id,
                info ? fmt::format(
                           "{}/{}",
                           tt::arch_to_str(static_cast<tt::ARCH>(info->arch)),
                           info->backend_type == SimulationBackendType::TTSIM ? "ttsim" : "rtl")
                     : "-",
                socket_path.string(),
                // A host from before the simulator was served reports none; say so rather than
                // printing an empty column.
                info && !info->simulator_path.empty() ? info->simulator_path : "-");
        }
    }
    return 0;
}

int cmd_kill(int server_index) {
    const std::vector<SimulationServerInfo> servers = scan_and_clear_up_logs().live;
    const auto it = std::find_if(servers.begin(), servers.end(), [server_index](const SimulationServerInfo& server) {
        return server.index == server_index;
    });
    if (it == servers.end() || it->sockets.empty()) {
        log_error(
            tt::LogUMD, "No simulation server {} with a socket to shut down; see `sim_server list`.", server_index);
        return 1;
    }

    // The host is one process, so a SHUTDOWN on any of its chip sockets stops it and closes the rest.
    SimulationClient client(it->sockets.begin()->second);
    client.attach();
    SimulationServerRequest request;
    request.command = SimulationServerCommand::SHUTDOWN;
    const SimulationServerResponse response = decode_response(client.transact(encode(request)));
    if (response.status != 0) {
        log_error(tt::LogUMD, "Server {} did not acknowledge shutdown (status {}).", server_index, response.status);
        return 1;
    }
    std::cout << fmt::format("Requested shutdown of simulation server {}.\n", server_index);
    return 0;
}

int cmd_prune() {
    const std::vector<SimulationServerInfo> pruned = scan_and_clear_up_logs().removed;
    for (const SimulationServerInfo& server : pruned) {
        std::cout << fmt::format("pruned server {} ({})\n", server.index, server.directory.string());
    }
    if (pruned.empty()) {
        std::cout << "Nothing to prune.\n";
    }
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    cxxopts::Options options("sim_server", "Manage simulation hosts (start / list / kill / prune).");
    // clang-format off
    options.add_options()
        ("command",  "start | list | kill | prune",                            cxxopts::value<std::string>())
        ("arg",      "start: <simulator.so | rtl-dir>;  kill: <server index>", cxxopts::value<std::string>())
        ("d,detach", "start: serve in the background, and report where")
        ("h,help",   "Print usage");
    // clang-format on
    options.parse_positional({"command", "arg"});
    options.positional_help("<command> [arg]");

    const auto result = options.parse(argc, argv);
    if (result.count("help") || !result.count("command")) {
        std::cout << options.help() << std::endl;
        return result.count("help") ? 0 : 2;
    }

    const std::string command = result["command"].as<std::string>();
    const std::string arg = result.count("arg") ? result["arg"].as<std::string>() : "";
    if ((command == "start" || command == "kill") && arg.empty()) {
        log_error(tt::LogUMD, "sim_server {} requires an argument; see --help.", command);
        return 2;
    }

    try {
        if (command == "list") {
            return cmd_list();
        }
        if (command == "start") {
            return cmd_start(arg, result.count("detach") != 0);
        }
        if (command == "kill") {
            return cmd_kill(std::stoi(arg));
        }
        if (command == "prune") {
            return cmd_prune();
        }
    } catch (const std::exception& e) {
        log_error(tt::LogUMD, "sim_server {} failed: {}", command, e.what());
        return 1;
    }

    log_error(tt::LogUMD, "Unknown command '{}'; see --help.", command);
    return 2;
}
