// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Includes chippy, so this file is compiled as C++20 and only with TT_UMD_BUILD_GRENDEL_JTAG.

#include <fmt/format.h>

#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "emu_axi_transport.h"  // chippy
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/chippy_bus_transports.hpp"
#include "tt_device/protocol/emu_axi_reply.hpp"

namespace tt::umd {

namespace {

// chippy splits a transfer into accesses of this size; a smaller value selects the same 32-bit path.
constexpr size_t EMU_AXI_WORD = sizeof(uint32_t);

// One connection to the AXI command server, shared by the bus transports of a package. The server
// pairs one command with one reply and keeps one selected chiplet, so the mutex covers a chiplet
// select together with the transfer that follows it.
//
// The socket outlives this object: chippy closes it only in teardown(), which sends QUIT first, and
// QUIT ends the emulator session for whoever owns the server. So the connection stays open until the
// process exits, also when opening the endpoint fails after the socket connected.
struct EmuAxiConnection {
    EmuAxiConnection(const std::string& host, uint16_t port) : server(host, port) {}

    chippy::transport::emu_axi::EmuAxiTransport server;
    std::mutex mutex;
    // False for a server that models a single chiplet, which has nothing to select.
    bool selects_chiplets = true;
};

// A GET_CHIPLET reply that is a chiplet id comes from a multi-chiplet server. Any other reply,
// an error reply included, comes from a server that models a single chiplet; such a server accepts
// and ignores SELECT_CHIPLET, so a select cannot tell the two apart. A probe with no reply at all is
// a failed connection and is rethrown.
bool emu_axi_server_selects_chiplets(chippy::transport::emu_axi::EmuAxiTransport& server) {
    try {
        return emu_axi_is_chiplet_id(server.get_chiplet());
    } catch (const std::exception& e) {
        if (emu_axi_is_reply_error(e.what())) {
            return false;
        }
        throw;
    }
}

class EmuAxiBusTransport : public BusTransport {
public:
    EmuAxiBusTransport(std::shared_ptr<EmuAxiConnection> connection, std::string chiplet_id) :
        connection_(std::move(connection)), chiplet_id_(std::move(chiplet_id)) {}

    void read(uint64_t local_address, void* data, size_t size) override {
        const std::lock_guard<std::mutex> lock(connection_->mutex);
        try {
            select();
            connection_->server.read(size, EMU_AXI_WORD, local_address, data);
        } catch (const std::exception& e) {
            fail("read", local_address, size, e.what());
        }
    }

    void write(uint64_t local_address, const void* data, size_t size) override {
        const std::lock_guard<std::mutex> lock(connection_->mutex);
        try {
            select();
            // chippy's write() takes a non-const buffer and only reads it.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
            connection_->server.write(size, EMU_AXI_WORD, local_address, const_cast<void*>(data));
        } catch (const std::exception& e) {
            fail("write", local_address, size, e.what());
        }
    }

private:
    void select() {
        if (connection_->selects_chiplets) {
            connection_->server.select_chiplet(chiplet_id_);
        }
    }

    [[noreturn]] void fail(const char* operation, uint64_t local_address, size_t size, const char* reason) const {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "emu_axi {} of {} bytes on bus {} at chiplet-local address {:#x} failed: {}",
                operation,
                size,
                chiplet_id_,
                local_address,
                reason));
    }

    std::shared_ptr<EmuAxiConnection> connection_;
    std::string chiplet_id_;
};

}  // namespace

std::vector<std::unique_ptr<BusTransport>> make_emu_axi_bus_transports(
    const EndpointDiscoveryOptions& options, const att::PackageMaps& package) {
    UMD_ASSERT(
        !package.buses.empty(), error::RuntimeError, fmt::format("Package '{}' has no chiplet bus.", package.name));
    std::shared_ptr<EmuAxiConnection> connection;
    try {
        connection = std::make_shared<EmuAxiConnection>(options.host, options.port);
        connection->selects_chiplets = emu_axi_server_selects_chiplets(connection->server);
        if (!options.skip_init) {
            connection->server.initialize();
        }
    } catch (const std::exception& e) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("emu_axi endpoint {}:{} could not be opened: {}", options.host, options.port, e.what()));
    }
    // With nothing to select, every bus would reach the server's one chiplet.
    UMD_ASSERT(
        connection->selects_chiplets || package.buses.size() == 1,
        error::RuntimeError,
        fmt::format(
            "emu_axi endpoint {}:{} models a single chiplet, and package '{}' has {} chiplet buses.",
            options.host,
            options.port,
            package.name,
            package.buses.size()));

    std::vector<std::unique_ptr<BusTransport>> buses;
    buses.reserve(package.buses.size());
    for (uint32_t i = 0; i < package.buses.size(); ++i) {
        buses.push_back(std::make_unique<EmuAxiBusTransport>(connection, package.buses[i].emu_axi_id));
    }
    return buses;
}

}  // namespace tt::umd
