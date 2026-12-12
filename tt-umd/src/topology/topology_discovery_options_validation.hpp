// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/topology/topology_discovery_options.hpp"

namespace tt::umd {

/**
 * Checks the fields of @p options that choose the discovery backend. Needs no device.
 *
 * - `endpoint` needs `io_device_type` AXI or JTAG, and AXI or JTAG needs `endpoint`, unless `simulation` is
 *   set: the simulation path then reports the transport itself.
 * - `endpoint` excludes `simulation` and `use_safe_api`.
 * - `endpoint` needs a `soc_descriptor_path`.
 *
 * The fields of `endpoint` itself are checked by validate_endpoint_options when the device is built.
 *
 * @throws error::RuntimeError with the message "<field>: <problem>; expected <x>, got <y>".
 */
void validate_discovery_options(const TopologyDiscoveryOptions& options);

}  // namespace tt::umd
