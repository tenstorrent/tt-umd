// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/types/communication_protocol.hpp"

namespace tt::umd {

namespace att {
struct PackageMaps;
}

/**
 * One chiplet's bus, as the emulator AXI back door or a JTAG2AXI bridge presents it. Addresses are
 * chiplet-local. The address is 4-byte aligned and the size a non-zero multiple of 4; a transfer is
 * one call, whatever its size.
 *
 * An implementation owns its connection, or shares it with the other buses of its package, and
 * serializes its own accesses on it. A failed access throws; it is never logged and dropped, and a
 * failed read never returns data.
 */
class BusTransport {
public:
    virtual ~BusTransport() = default;

    virtual void read(uint64_t local_address, void* data, size_t size) = 0;
    virtual void write(uint64_t local_address, const void* data, size_t size) = 0;
};

/**
 * Builds one BusTransport per entry of package.buses, in that order. chain_positions comes from
 * resolve_chain_positions: one per bus for JTAG, empty for AXI.
 */
using BusTransportFactory = std::function<std::vector<std::unique_ptr<BusTransport>>(
    IODeviceType transport,
    const EndpointDiscoveryOptions& options,
    const att::PackageMaps& package,
    const std::vector<uint32_t>& chain_positions)>;

}  // namespace tt::umd
