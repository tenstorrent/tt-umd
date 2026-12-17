// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "tt_device/protocol/bus_transport.hpp"

/**
 * The bus transports that speak to a live endpoint through chippy. Defined only in builds with
 * TT_UMD_BUILD_GRENDEL_JTAG. This header names no chippy type, so including it needs no chippy.
 */
namespace tt::umd {

/**
 * The BusTransportFactory of a device model on a live endpoint: builds the bus transports of
 * @p transport for every bus of @p package, opening the connection they share.
 *
 * @throws error::RuntimeError naming the transport when it has no chippy-backed bus transports, and
 *         naming the endpoint when the connection cannot be opened.
 */
std::vector<std::unique_ptr<BusTransport>> make_chippy_bus_transports(
    IODeviceType transport,
    const EndpointDiscoveryOptions& options,
    const att::PackageMaps& package,
    const std::vector<uint32_t>& chain_positions);

/**
 * One bus transport per bus of @p package on the emulator AXI command server at options.host and
 * options.port. They share one connection and its mutex; each transfer selects its chiplet by the
 * bus's emu_axi_id and runs under that mutex, unless the server models a single chiplet, which has
 * nothing to select. Sends INIT once when options.skip_init is false. QUIT is never sent: it would
 * end the emulator session for whoever owns the server.
 *
 * @throws error::RuntimeError naming the endpoint when the connection or INIT fails, and when the
 *         server models a single chiplet and @p package has more than one bus.
 */
std::vector<std::unique_ptr<BusTransport>> make_emu_axi_bus_transports(
    const EndpointDiscoveryOptions& options, const att::PackageMaps& package);

/**
 * One bus transport per bus of @p package on the OpenOCD TCL endpoint at options.host and
 * options.port, speaking JTAG2AXI options.jtag2axi_version. Bus i drives the TAP at
 * chain_positions[i]. They share one connection and its mutex, which each transfer holds. A
 * transfer is issued as 32-bit AXI accesses, lowest address first.
 *
 * Attaches only: OpenOCD, its probe and its scan chain are set up by the caller, and nothing is
 * sent when the transports are built. options.host is a name or an address; only its IPv4 addresses
 * are used.
 *
 * A transfer that fails in the connection itself, and not in an AXI access, ends the connection:
 * every later transfer on any of these bus transports throws without using it.
 *
 * @throws error::RuntimeError naming the endpoint when options.host does not resolve to an IPv4
 *         address or the connection fails; and when @p package has no bus, @p chain_positions does
 *         not hold one position per bus, or options.jtag2axi_version is not a known version.
 */
std::vector<std::unique_ptr<BusTransport>> make_jtag2axi_bus_transports(
    const EndpointDiscoveryOptions& options,
    const att::PackageMaps& package,
    const std::vector<uint32_t>& chain_positions);

}  // namespace tt::umd
