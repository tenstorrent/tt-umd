// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/chiplet_router.hpp"

namespace tt::umd {

/**
 * Device I/O of a Grendel chiplet package over per-chiplet buses: the emulator AXI back door and
 * JTAG2AXI, which differ only in the bus transports the router holds.
 *
 * The address is the flat address the endpoint resolver gives for the package's chiplet-local table.
 * It names its own target, so only the origin coordinate is accepted, and only NOC0.
 *
 * - Data: the address is 4-byte aligned. A transfer of a multiple of 4 bytes reaches the bus
 *   transport as one transfer. For any other size the whole words go as one transfer, and the
 *   trailing partial word is a read of its 32-bit word, plus, for a write, a write of that word with
 *   the given bytes replaced. That read-modify-write is not atomic against device-side writers.
 * - Control: the size is a non-zero multiple of the register width (4 or 8 bytes) and the address is
 *   aligned to that width. The transfer then takes the data path, so it reaches the bus transport
 *   as one transfer.
 * - No multicast and no I/O window.
 *
 * Every call holds one mutex for its whole duration, so calls from several threads are serialized and
 * a partial-word read-modify-write is not interleaved with another access through this object.
 *
 * @throws error::RuntimeError from every access for a coordinate other than the origin, a NOC other
 *         than NOC0, a misaligned address, a control size outside the above, an address the
 *         router cannot route, and a failed bus transport access.
 */
class ChipletBusProtocol : public DeviceProtocol {
public:
    explicit ChipletBusProtocol(ChipletRouter router);

    void read_data(void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void write_data(
        const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void read_ctrl(
        void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;
    void write_ctrl(
        const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;

    /** Always false: there is no multicast on these buses, so the caller must unicast. */
    [[nodiscard]] bool write_to_core_range(
        const void* src, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, size_t size, NocId noc_id) override;

    /** Always 0: an endpoint reaches one package, which is device 0. */
    int get_mmio_id() override;

private:
    void read_locked(void* dst, uint64_t addr, size_t size);
    void write_locked(const void* src, uint64_t addr, size_t size);

    ChipletRouter router_;
    std::mutex mutex_;
};

}  // namespace tt::umd
