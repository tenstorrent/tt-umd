// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "tt-umd/types/xy_pair.hpp"

typedef struct nng_aio nng_aio;
typedef struct nng_socket_s nng_socket;
typedef struct nng_listener_s nng_listener;

namespace tt::umd {

class SimulationHost {
public:
    /**
     * Single-consumer cancellable receiver bound to a SimulationHost.
     *
     * The referenced SimulationHost must outlive this receiver. Only one thread may call recv() at
     * a time, and the receiving thread must finish before this receiver is destroyed.
     */
    class CancellableRecv {
    public:
        explicit CancellableRecv(SimulationHost &host);
        ~CancellableRecv();

        CancellableRecv(const CancellableRecv &) = delete;
        CancellableRecv &operator=(const CancellableRecv &) = delete;

        /**
         * Wait for a message from the remote until one arrives or cancel() is called.
         * Returns the payload size with @p data_ptr allocated via nng_alloc (caller frees with
         * nng_free), or 0 if cancelled or on error.
         */
        size_t recv(void **data_ptr);

        /** Same as recv(void **), also returning 0 if @p timeout_ms elapses first. */
        size_t recv(void **data_ptr, int timeout_ms);

        /**
         * Cancel any in-flight or subsequent recv() on this receiver until reset() is called.
         * Safe to call from another thread before, during, or after recv().
         */
        void cancel();

        /**
         * Clear a prior cancellation before starting a new receive loop.
         * Must not be called concurrently with recv().
         */
        void reset();

    private:
        SimulationHost &host_;
        std::mutex state_mutex_;
        bool cancelled_ = false;
        nng_aio *aio_ = nullptr;
    };

    SimulationHost();
    ~SimulationHost();

    /**
     * Create the listener. With an empty @p suffix, reads NNG_SOCKET_LOCAL_PORT and exports
     * NNG_SOCKET_ADDR; otherwise reads NNG_SOCKET_LOCAL_PORT_<suffix> and exports
     * NNG_SOCKET_ADDR_<suffix>. @p suffix must be [A-Za-z0-9_]+, so run.sh can read the variables.
     * An address already set is kept when the port is pinned, and replaced when it is generated.
     * The listener accepts on every interface, or only on localhost with TT_SIMULATOR_LOCALHOST set.
     */
    void init(const std::string &suffix = "");
    void start_host();
    void send_to_device(uint8_t *buf, size_t buf_size);
    size_t recv_from_device(void **data_ptr);
    size_t recv_from_device(void **data_ptr, int timeout_ms);

private:
    std::unique_ptr<nng_socket> host_socket;
    std::unique_ptr<nng_listener> host_listener;
};

}  // namespace tt::umd
