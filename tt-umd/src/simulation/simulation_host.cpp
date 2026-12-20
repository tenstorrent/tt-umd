// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/simulation/simulation_host.hpp"

#include <arpa/inet.h>
#include <fmt/format.h>
#include <netinet/in.h>
#include <nng/nng.h>
#include <nng/protocol/pair1/pair.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <sstream>
#include <string>
#include <tt-logger/tt-logger.hpp>

#include "tt-umd-utils/error.hpp"

namespace tt::umd {

bool is_port_free(uint16_t port) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    bool free = (bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    close(sock);
    return free;
}

SimulationHost::SimulationHost() {
    // Initialize socket and listener.
    host_socket = std::make_unique<nng_socket>();
    host_listener = std::make_unique<nng_listener>();
}

void SimulationHost::init(const std::string &suffix) {
    UMD_ASSERT(
        std::all_of(
            suffix.begin(),
            suffix.end(),
            [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }),
        error::RuntimeError,
        fmt::format("Socket name '{}' must be [A-Za-z0-9_]+: it names the NNG_SOCKET_ADDR_<name> variable.", suffix));
    const std::string env_suffix = suffix.empty() ? "" : "_" + suffix;
    const std::string local_port_var = "NNG_SOCKET_LOCAL_PORT" + env_suffix;
    const std::string addr_var = "NNG_SOCKET_ADDR" + env_suffix;

    const char *local_socket_port_str = std::getenv(local_port_var.c_str());
    std::string nng_socket_addr_str;

    // Generate socket address with hostname and random port.
    const bool local_only = std::getenv("TT_SIMULATOR_LOCALHOST") != nullptr;
    char hostname[256];
    if (local_only || gethostname(hostname, sizeof(hostname)) != 0) {
        strcpy(hostname, "localhost");
    }

    uint16_t port;

    if (local_socket_port_str) {
        const int parsed_port = atoi(local_socket_port_str);
        UMD_ASSERT(
            parsed_port >= 0 && parsed_port < UINT16_MAX,
            error::RuntimeError,
            fmt::format("Given port {} must be in range 0-{}.", local_port_var, UINT16_MAX));
        port = static_cast<uint16_t>(parsed_port);
        log_info(tt::LogEmulationDriver, "Using specified {}: {}", local_port_var, port);
    } else {
        // Generate random port in range 50000-59999.
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<uint16_t> dis(50000, 59999);

        do {
            port = dis(gen);
        } while (!is_port_free(port));
        log_info(tt::LogEmulationDriver, "Using generated port: {}", port);
    }

    std::ostringstream ss;
    ss << "tcp://" << hostname << ":" << port;
    nng_socket_addr_str = ss.str();

    // Export the address for client to use. One already set is kept only with a pinned port, where
    // it can be the address the client dials through a port forward. With a generated port it can't
    // name this listener: it is stale, left by an earlier open in this process.
    if (local_socket_port_str == nullptr || std::getenv(addr_var.c_str()) == nullptr) {
        setenv(addr_var.c_str(), nng_socket_addr_str.c_str(), 1);
        log_info(tt::LogEmulationDriver, "Generated {}: {}", addr_var, nng_socket_addr_str);
    }

    // Listen on every interface rather than on what the hostname resolves to here: on a default
    // Ubuntu host that is 127.0.1.1, which a simulator on another machine can't reach.
    const std::string listen_addr = fmt::format("tcp://{}:{}", local_only ? "localhost" : "*", port);

    // Open socket and create listener (server mode).
    log_info(tt::LogEmulationDriver, "Listening on: {}", listen_addr);
    nng_pair1_open(host_socket.get());
    int rv = nng_listener_create(host_listener.get(), *host_socket, listen_addr.c_str());
    UMD_ASSERT(
        rv == 0, error::RuntimeError, fmt::format("Failed to create listener: {} {}", nng_strerror(rv), listen_addr));
}

SimulationHost::~SimulationHost() {
    nng_listener_close(*host_listener);
    nng_close(*host_socket);
}

void SimulationHost::start_host() {
    // Start listening for connections from client.
    int rv = nng_listener_start(*host_listener, 0);
    if (rv != 0) {
        log_error(tt::LogEmulationDriver, "Failed to start listener: {}", nng_strerror(rv));
        return;
    }

    log_info(tt::LogEmulationDriver, "Server started, waiting for client to connect...");
}

void SimulationHost::send_to_device(uint8_t *buf, size_t buf_size) {
    int rv;
    log_debug(tt::LogEmulationDriver, "Sending messsage to remote..");

    void *msg = nng_alloc(buf_size);
    std::memcpy(msg, buf, buf_size);

    rv = nng_send(*host_socket, msg, buf_size, NNG_FLAG_ALLOC);
    log_debug(tt::LogEmulationDriver, "Message sent.");
    if (rv != 0) {
        log_info(tt::LogEmulationDriver, "Failed to send message to remote: {}", nng_strerror(rv));
    }
}

size_t SimulationHost::recv_from_device(void **data_ptr) { return recv_from_device(data_ptr, NNG_DURATION_INFINITE); }

size_t SimulationHost::recv_from_device(void **data_ptr, int timeout_ms) {
    int rv;
    size_t data_size = 0;

    log_debug(tt::LogEmulationDriver, "Receiving message from remote with timeout {}ms..", timeout_ms);

    // Set receive timeout.
    rv = nng_socket_set_ms(*host_socket, NNG_OPT_RECVTIMEO, timeout_ms);
    if (rv != 0) {
        log_error(tt::LogEmulationDriver, "Failed to set receive timeout: {}", nng_strerror(rv));
        return 0;
    }

    // Receive with timeout.
    rv = nng_recv(*host_socket, data_ptr, &data_size, NNG_FLAG_ALLOC);

    if (rv == NNG_ETIMEDOUT) {
        log_debug(tt::LogEmulationDriver, "Receive timed out after {}ms.", timeout_ms);
        return 0;
    } else if (rv != 0) {
        log_info(tt::LogEmulationDriver, "Failed to receive message from remote: {}", nng_strerror(rv));
        return 0;
    }

    log_debug(tt::LogEmulationDriver, "Message received.");
    return data_size;
}

SimulationHost::CancellableRecv::CancellableRecv(SimulationHost &host) : host_(host) {
    const int rv = nng_aio_alloc(&aio_, nullptr, nullptr);
    UMD_ASSERT(rv == 0, error::RuntimeError, fmt::format("Failed to allocate NNG AIO: {}", nng_strerror(rv)));
}

SimulationHost::CancellableRecv::~CancellableRecv() {
    if (aio_ != nullptr) {
        nng_aio_stop(aio_);
        nng_aio_free(aio_);
    }
}

size_t SimulationHost::CancellableRecv::recv(void **data_ptr) { return recv(data_ptr, NNG_DURATION_INFINITE); }

size_t SimulationHost::CancellableRecv::recv(void **data_ptr, int timeout_ms) {
    *data_ptr = nullptr;
    {
        // Serialize submission against cancel() so a cancellation arriving between the cancelled_
        // check and nng_recv_aio() cannot be missed.
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (cancelled_) {
            return 0;
        }
        nng_aio_set_timeout(aio_, timeout_ms);
        nng_recv_aio(*host_.host_socket, aio_);
    }

    nng_aio_wait(aio_);

    const int rv = nng_aio_result(aio_);
    if (rv == NNG_ETIMEDOUT) {
        log_debug(tt::LogEmulationDriver, "Receive timed out after {}ms.", timeout_ms);
        return 0;
    }
    if (rv == NNG_ECANCELED) {
        log_debug(tt::LogEmulationDriver, "Receive canceled.");
        return 0;
    }
    if (rv != 0) {
        log_info(tt::LogEmulationDriver, "Failed to receive message from remote: {}", nng_strerror(rv));
        return 0;
    }

    nng_msg *msg = nng_aio_get_msg(aio_);
    nng_aio_set_msg(aio_, nullptr);
    if (msg == nullptr) {
        return 0;
    }

    const size_t data_size = nng_msg_len(msg);
    if (data_size == 0) {
        nng_msg_free(msg);
        return 0;
    }

    void *buf = nng_alloc(data_size);
    if (buf == nullptr) {
        log_error(tt::LogEmulationDriver, "Failed to allocate {} bytes for received message.", data_size);
        nng_msg_free(msg);
        return 0;
    }

    std::memcpy(buf, nng_msg_body(msg), data_size);
    nng_msg_free(msg);
    *data_ptr = buf;
    log_debug(tt::LogEmulationDriver, "Message received.");
    return data_size;
}

void SimulationHost::CancellableRecv::cancel() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cancelled_ = true;
    nng_aio_cancel(aio_);
}

void SimulationHost::CancellableRecv::reset() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cancelled_ = false;
}

}  // namespace tt::umd
