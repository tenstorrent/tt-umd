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
    send_to_device(buf, buf_size, NNG_DURATION_INFINITE);
}

void SimulationHost::send_to_device(uint8_t *buf, size_t buf_size, int timeout_ms) {
    log_debug(tt::LogEmulationDriver, "Sending messsage to remote..");

    // nng_send() bounds a send only by the socket-wide send timeout; an aio bounds this one send.
    nng_msg *msg = nullptr;
    int rv = nng_msg_alloc(&msg, buf_size);
    nng_aio *aio = nullptr;
    if (rv == 0) {
        std::memcpy(nng_msg_body(msg), buf, buf_size);
        rv = nng_aio_alloc(&aio, nullptr, nullptr);
    }
    if (rv == 0) {
        nng_aio_set_msg(aio, msg);
        nng_aio_set_timeout(aio, timeout_ms);
        nng_send_aio(*host_socket, aio);
        nng_aio_wait(aio);
        rv = nng_aio_result(aio);
        nng_aio_free(aio);
    }
    // The socket owns the message only once it is sent.
    if (rv != 0 && msg != nullptr) {
        nng_msg_free(msg);
    }

    if (rv != 0) {
        log_info(tt::LogEmulationDriver, "Failed to send message to remote: {}", nng_strerror(rv));
        return;
    }
    log_debug(tt::LogEmulationDriver, "Message sent.");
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

}  // namespace tt::umd
