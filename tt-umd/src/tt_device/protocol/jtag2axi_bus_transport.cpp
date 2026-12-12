// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Includes chippy, so this file is compiled as C++20 and only with TT_UMD_BUILD_GRENDEL_JTAG.

#include <arpa/inet.h>
#include <fmt/format.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "jtag2axi_transport_interface.h"  // chippy
#include "jtag2axi_v1_transport.h"         // chippy
#include "jtag2axi_v2_transport.h"         // chippy
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/chippy_bus_transports.hpp"

namespace tt::umd {

namespace {

using Jtag2AxiTap = chippy::transport::jtag2axi::Jtag2AxiTransportInterface;

// chippy issues a transfer as single AXI accesses of this size, lowest address first; a smaller
// value selects the same 32-bit path.
constexpr size_t JTAG2AXI_WORD = sizeof(uint32_t);

// One OpenOCD TCL connection, shared by the bus transports of a package. OpenOCD pairs one command
// with one reply, so every transfer runs under the mutex.
struct Jtag2AxiConnection {
    // host:port as the caller gave it.
    std::string endpoint;
    std::mutex mutex;
    // Set when a transfer failed in the connection itself and not in an AXI access. The connection is
    // not used again: chippy sends without MSG_NOSIGNAL, so another send on a dropped connection
    // raises SIGPIPE, and after a reply that was cut short the next reply cannot be paired with its
    // command.
    bool failed = false;
};

class Jtag2AxiBusTransport : public BusTransport {
public:
    Jtag2AxiBusTransport(
        std::shared_ptr<Jtag2AxiConnection> connection,
        std::shared_ptr<Jtag2AxiTap> tap,
        const att::PackageBus& bus,
        uint32_t chain_position) :
        connection_(std::move(connection)),
        tap_(std::move(tap)),
        bus_(fmt::format("{} ({} {})", bus.emu_axi_id, chiplet_name(bus.chiplet), bus.instance)),
        chain_position_(chain_position) {}

    void read(uint64_t local_address, void* data, size_t size) override {
        transfer("read", local_address, size, [&] { tap_->read(size, JTAG2AXI_WORD, local_address, data); });
    }

    void write(uint64_t local_address, const void* data, size_t size) override {
        transfer("write", local_address, size, [&] {
            // chippy's write() takes a non-const buffer and only reads it.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
            tap_->write(size, JTAG2AXI_WORD, local_address, const_cast<void*>(data));
        });
    }

private:
    template <typename Access>
    void transfer(const char* operation, uint64_t local_address, size_t size, const Access& access) {
        const std::lock_guard<std::mutex> lock(connection_->mutex);
        if (connection_->failed) {
            fail(
                operation,
                local_address,
                size,
                "connection failed",
                fmt::format(
                    "the connection to jtag2axi endpoint {} failed in an earlier transfer and is not used again",
                    connection_->endpoint));
        }
        try {
            access();
        } catch (const chippy::transport::jtag2axi::Jtag2AxiAccessError& e) {
            fail(operation, local_address, size, "access error", e.what());
        } catch (const chippy::transport::jtag2axi::Jtag2AxiBusyTimeout& e) {
            fail(operation, local_address, size, "busy timeout", e.what());
        } catch (const std::exception& e) {
            connection_->failed = true;
            fail(operation, local_address, size, "transport error", e.what());
        }
    }

    [[noreturn]] void fail(
        const char* operation, uint64_t local_address, size_t size, const char* kind, const std::string& reason) const {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "jtag2axi {} of {} bytes on bus {}, chain position {}, at chiplet-local address {:#x} failed ({}): {}",
                operation,
                size,
                bus_,
                chain_position_,
                local_address,
                kind,
                reason));
    }

    std::shared_ptr<Jtag2AxiConnection> connection_;
    std::shared_ptr<Jtag2AxiTap> tap_;
    std::string bus_;
    uint32_t chain_position_;
};

// chippy's client takes a numeric IPv4 address only.
std::string jtag2axi_resolve_ipv4(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    const int status = getaddrinfo(host.c_str(), nullptr, &hints, &found);
    const std::unique_ptr<addrinfo, void (*)(addrinfo*)> addresses(found, freeaddrinfo);
    if (status != 0 || found == nullptr || found->ai_addrlen < sizeof(sockaddr_in)) {
        throw std::runtime_error(fmt::format(
            "host '{}' does not resolve to an IPv4 address{}{}",
            host,
            status != 0 ? ": " : "",
            status != 0 ? gai_strerror(status) : ""));
    }
    sockaddr_in address{};
    std::memcpy(&address, found->ai_addr, sizeof(address));
    char text[INET_ADDRSTRLEN] = {};
    if (inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text)) == nullptr) {
        throw std::runtime_error(fmt::format("host '{}' resolves to an address that cannot be printed", host));
    }
    return text;
}

std::shared_ptr<Jtag2AxiTap> jtag2axi_open(
    const EndpointDiscoveryOptions& options, const std::string& address, uint32_t chain_position) {
    switch (options.jtag2axi_version) {
        case Jtag2AxiVersion::V1:
            return std::make_shared<chippy::transport::jtag2axi::v1::Jtag2AxiV1Transport>(
                address, options.port, chain_position);
        case Jtag2AxiVersion::V2:
            return std::make_shared<chippy::transport::jtag2axi::v2::Jtag2AxiV2Transport>(
                address, options.port, chain_position);
    }
    UMD_THROW(
        error::RuntimeError,
        fmt::format(
            "jtag2axi_version: not a JTAG2AXI version; expected V1 or V2, got {}",
            static_cast<int>(options.jtag2axi_version)));
}

}  // namespace

std::vector<std::unique_ptr<BusTransport>> make_jtag2axi_bus_transports(
    const EndpointDiscoveryOptions& options,
    const att::PackageMaps& package,
    const std::vector<uint32_t>& chain_positions) {
    UMD_ASSERT(
        !package.buses.empty(), error::RuntimeError, fmt::format("Package '{}' has no chiplet bus.", package.name));
    UMD_ASSERT(
        chain_positions.size() == package.buses.size(),
        error::RuntimeError,
        fmt::format(
            "Package '{}' has {} chiplet buses, and {} JTAG chain positions were resolved for them.",
            package.name,
            package.buses.size(),
            chain_positions.size()));

    std::vector<std::shared_ptr<Jtag2AxiTap>> taps;
    taps.reserve(chain_positions.size());
    try {
        taps.push_back(jtag2axi_open(options, jtag2axi_resolve_ipv4(options.host), chain_positions.front()));
        for (size_t i = 1; i < chain_positions.size(); ++i) {
            taps.push_back(taps.front()->make_transport_from_tcp_client(chain_positions[i]));
        }
    } catch (const error::UmdBaseException&) {
        throw;
    } catch (const std::exception& e) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("jtag2axi endpoint {}:{} could not be opened: {}", options.host, options.port, e.what()));
    }

    const auto connection = std::make_shared<Jtag2AxiConnection>();
    connection->endpoint = fmt::format("{}:{}", options.host, options.port);
    std::vector<std::unique_ptr<BusTransport>> buses;
    buses.reserve(package.buses.size());
    for (uint32_t i = 0; i < package.buses.size(); ++i) {
        buses.push_back(std::make_unique<Jtag2AxiBusTransport>(
            connection, std::move(taps[i]), package.buses[i], chain_positions[i]));
    }
    return buses;
}

}  // namespace tt::umd
