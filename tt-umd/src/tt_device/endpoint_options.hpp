// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <vector>

#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/types/communication_protocol.hpp"

namespace tt::umd {

namespace att {
struct PackageMaps;
}

/**
 * Checks the endpoint options of a Grendel chiplet package device against the transport and the
 * package's bus list. Opens no connection.
 *
 * - @p transport is AXI or JTAG.
 * - `host` is not empty and `port` is not zero.
 * - AXI: `chain_positions` is empty.
 * - JTAG: `jtag2axi_version` is V1 or V2. `chain_positions` holds one distinct position per bus of
 *   @p package; an empty list is accepted only for a one-bus package.
 *
 * @throws error::RuntimeError with the message "<field>: <problem>; expected <x>, got <y>".
 */
void validate_endpoint_options(
    IODeviceType transport, const EndpointDiscoveryOptions& options, const att::PackageMaps& package);

/**
 * The scan-chain position of each bus of @p package, in bus order: `chain_positions` as given, or {0}
 * for an empty list on a one-bus package. Empty for AXI. Call only after validate_endpoint_options.
 */
std::vector<uint32_t> resolve_chain_positions(
    IODeviceType transport, const EndpointDiscoveryOptions& options, const att::PackageMaps& package);

}  // namespace tt::umd
