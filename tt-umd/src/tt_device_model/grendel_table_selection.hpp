// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/coordinates/att/att_map.hpp"
#include "tt-umd/types/communication_protocol.hpp"

namespace tt::umd {

class SocArchDescriptor;

/**
 * The address table a Grendel device model resolves host accesses through, chosen from the
 * descriptor's `package` and the transport. Every Grendel model constructor calls this right after
 * it resolves the descriptor, before it builds anything else.
 *
 * - No `package`, kernel driver (PCIe): GRENDEL_QSR1_MAP.
 * - A chiplet package, AXI (emu_axi) or JTAG: the package's chiplet-local table.
 *
 * @return A table with static storage duration.
 * @throws error::RuntimeError reading "not supported yet" for a chiplet package over the kernel driver
 *         and for a descriptor without `package` over AXI or JTAG, naming the package or its absence
 *         and the transport; also for any other transport, and for an unknown package name.
 */
const att::MapData& select_address_table(const SocArchDescriptor& descriptor, IODeviceType transport);

}  // namespace tt::umd
