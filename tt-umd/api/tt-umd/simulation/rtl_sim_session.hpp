// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tt-umd/simulation/simulation_host.hpp"
#include "tt-umd/utils/timeouts.hpp"

namespace tt::umd {

class RtlSimChannel;

/**
 * One run of an RTL simulator build: launches <simulator_directory>/run.sh once and serves one
 * socket per name, each the host side of one access point. See SimulationHost::init() for the env
 * variables each name uses; an empty name is the single unnamed socket. The sockets are the ones
 * named at construction, which must be distinct, and the ones added before start(), which serves
 * them all. With launch_simulator false, it only serves its sockets and another process launches
 * run.sh (the run then spans several host processes). RtlSimCommunicator speaks the device protocol
 * over one of these sockets; a device is handed its socket as an RtlSimSocket. run.sh keeps running
 * for the whole run: its ending before every socket acked means the simulator failed to start. Unless
 * every socket's devices told the simulator to exit, run.sh's process group is stopped when the
 * session ends, and also when this process ends without destroying it, as on Ctrl+C or a crash:
 * SIGTERM, so a launcher can cancel its job, and SIGKILL if it hasn't ended 30 seconds later.
 */
class RtlSimSession {
public:
    RtlSimSession(
        const std::filesystem::path& simulator_directory,
        const std::vector<std::string>& sockets = {},
        bool launch_simulator = true);

    ~RtlSimSession();

    // Neither copyable nor movable: it owns the launched run.sh, so hold it by pointer.
    RtlSimSession(const RtlSimSession&) = delete;
    RtlSimSession& operator=(const RtlSimSession&) = delete;
    RtlSimSession(RtlSimSession&&) = delete;
    RtlSimSession& operator=(RtlSimSession&&) = delete;

    /**
     * Create every listener, launch run.sh if launching, then wait for the ack on each socket in
     * order, up to get_ack_timeout(@p ack_timeout) each. Once only.
     * Throws if there is no socket, a socket does not ack in time, or the launched run.sh ends before
     * every socket acked.
     */
    void start(std::optional<std::chrono::milliseconds> ack_timeout = std::nullopt);

    /**
     * How long start() waits for each socket's ack: @p ack_timeout if given, else
     * TT_UMD_RTL_SIM_ACK_TIMEOUT_S seconds if that variable is set, else timeout::RTL_SIM_ACK_TIMEOUT.
     * A value of the variable that is not a positive whole number of seconds is ignored with a warning.
     */
    static std::chrono::milliseconds get_ack_timeout(
        std::optional<std::chrono::milliseconds> ack_timeout = std::nullopt);

    /** The socket named @p name, added if the session doesn't serve it yet. Before start() only. */
    size_t add_socket(const std::string& name);

    size_t get_num_sockets() const;

    /** Socket @p socket's host; the session must have been started. */
    SimulationHost& get_host(size_t socket);

    /**
     * Socket @p socket's channel, shared by every communicator on the socket so that their requests
     * take turns. Communicators may attach to it before the session starts; it sends and receives
     * only once the session has started.
     */
    std::shared_ptr<RtlSimChannel> get_channel(size_t socket);

private:
    std::filesystem::path simulator_directory_;
    std::vector<std::string> sockets_;
    std::vector<std::unique_ptr<SimulationHost>> hosts_;
    // After hosts_, so each channel goes before the host it uses.
    std::vector<std::shared_ptr<RtlSimChannel>> channels_;
    bool launch_simulator_;
    bool started_ = false;
    // The process that runs run.sh, and this process's end of its socket; 0 and -1 when this session
    // doesn't launch run.sh. The pid is also 0 once start() has reaped the process.
    pid_t supervisor_pid_ = 0;
    int supervisor_fd_ = -1;
};

/**
 * One socket of an RtlSimSession: the access point a device talks over. It keeps the session alive,
 * so the run outlives every device using one of its sockets.
 */
class RtlSimSocket {
public:
    RtlSimSocket(std::shared_ptr<RtlSimSession> session, size_t socket);

    /** Socket @p name of @p session. @see RtlSimSession::add_socket() */
    RtlSimSocket(const std::shared_ptr<RtlSimSession>& session, const std::string& name);

    SimulationHost& get_host() const;

    /** This socket's channel. @see RtlSimSession::get_channel() */
    std::shared_ptr<RtlSimChannel> get_channel() const;

private:
    std::shared_ptr<RtlSimSession> session_;
    size_t socket_;
};

}  // namespace tt::umd
