// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <flatbuffers/flatbuffer_builder.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <queue>
#include <string>
#include <thread>

#include "tt-umd/simulation/rtl_sim_communicator.hpp"
#include "tt-umd/simulation/simulation_host.hpp"

namespace tt::umd {

/**
 * The host side of one socket, shared by every RtlSimCommunicator that talks over it. Several devices
 * may share a socket (their access points name the same host_access), and the remote neither tags
 * its responses nor tells devices apart, so everything per socket lives here: one thread receives all
 * the remote sends, responses wait in one queue, and one request is in flight at a time.
 */
class RtlSimChannel {
public:
    explicit RtlSimChannel(SimulationHost &host);

    ~RtlSimChannel();

    RtlSimChannel(const RtlSimChannel &) = delete;
    RtlSimChannel &operator=(const RtlSimChannel &) = delete;

    SimulationHost &get_host() { return host_; }

    /**
     * The socket is up: the remote has acked. Called once. The receive thread runs while the socket is
     * up and a communicator is attached, so whichever of start() and the first attach() comes second
     * starts it: an ip_layout build's devices attach first and their session starts the socket once
     * the last of them exists, while a single device attaches to a socket that is already up.
     * From then on, until the remote is told to exit or the channel goes, an interrupt of the process
     * reaches the channel (see rtl_sim_interrupt).
     */
    void start();

    /** A communicator starts using the channel, once per communicator, before or after start(). */
    void attach();

    /**
     * A communicator stops using the channel. The last one stops the receive thread and, with
     * @p send_exit and the socket up, tells the remote to exit unless an interrupt already did.
     */
    void detach(bool send_exit);

    /**
     * The process was interrupted: tell the remote to exit, unless it was told already, without waiting
     * long on a remote that is gone or not reading. Safe to call from any thread.
     */
    void interrupt();

    /**
     * Held for a whole request: from its send to its response, and across the read and write of a
     * sub-word write. Communicators on the socket take turns through it.
     */
    std::mutex &request_mutex() { return request_mutex_; }

    /** Send one message to the remote; dropped once the remote was told to exit. */
    void send(const flatbuffers::FlatBufferBuilder &message);

    /**
     * The next response the receive thread queued; empty once the thread has stopped, or once the
     * remote was told to exit and nothing is queued.
     */
    RtlSimCommunicator::ReceivedMessage wait_for_response();

    /**
     * Where the remote's host memory requests go. The socket has one host memory, so the first
     * communicator to set them keeps them until it clears them; a later one is told so and ignored.
     */
    void set_ram_callbacks(
        const RtlSimCommunicator *owner,
        RtlSimCommunicator::RamWriteCallback write_cb,
        RtlSimCommunicator::RamReadCallback read_cb);

    /**
     * Drops the callbacks if @p owner set them. Until another communicator sets them, the remote's
     * host memory writes are dropped and its reads get zeros.
     */
    void clear_ram_callbacks(const RtlSimCommunicator *owner);

private:
    // Called with users_mutex_ held.
    void start_receiving();
    void receive_loop();
    void handle_ram_write(const void *notification);
    void handle_ram_read(const void *notification);
    void stop_receiving();

    SimulationHost &host_;

    // Serializes sends: requests, and the receive thread's answers to host memory reads.
    std::mutex send_mutex_;
    std::mutex request_mutex_;

    std::mutex users_mutex_;
    size_t users_ = 0;
    bool started_ = false;
    // Set by whichever of teardown and an interrupt tells the remote to exit. The remote stops serving
    // then, so the channel stops talking to it: a request after that would wait forever.
    std::atomic<bool> told_to_exit_{false};

    std::thread receive_thread_;
    std::atomic<bool> receiving_{false};

    std::queue<RtlSimCommunicator::ReceivedMessage> responses_;
    std::mutex responses_mutex_;
    std::condition_variable responses_cv_;

    std::mutex callbacks_mutex_;
    const RtlSimCommunicator *ram_callbacks_owner_ = nullptr;
    RtlSimCommunicator::RamWriteCallback ram_write_callback_;
    RtlSimCommunicator::RamReadCallback ram_read_callback_;
};

}  // namespace tt::umd
