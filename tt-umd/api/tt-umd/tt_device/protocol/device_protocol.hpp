/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

/**
 * @brief Uniform device I/O interface across all transports.
 *
 * Implemented by each transport (PCIe, JTAG, Remote/Ethernet) to provide
 * data and control path operations. Data operations are optimized for
 * throughput. Control operations are optimized for ordered transactions.
 *
 */
class DeviceProtocol {
public:
    virtual ~DeviceProtocol() = default;

    /**
     * @brief Reads a block of data from a device core into a host buffer, suited for bulk data transfers.
     *
     * A transport that cannot honour the requested ordering serves it as IoOrdering::STRICT.
     *
     * @param dst Pointer to the destination host buffer.
     * @param core Target core coordinates.
     * @param addr Device address on the target core.
     * @param size Number of bytes to read.
     * @param noc_id NOC to route through.
     * @param ordering Transaction ordering mode of the transfer.
     */
    virtual void read_data(
        void* dst,
        tt_xy_pair core,
        uint64_t addr,
        size_t size,
        NocId noc_id,
        IoOrdering ordering = IoOrdering::STRICT) = 0;

    /**
     * @brief Writes a block of host data to a device core, suited for bulk data transfers.
     *
     * A transport that cannot honour the requested ordering serves it as IoOrdering::STRICT.
     *
     * @param src Pointer to the source host memory.
     * @param core Target core coordinates.
     * @param addr Device address on the target core.
     * @param size Number of bytes to write.
     * @param noc_id NOC to route through.
     * @param ordering Transaction ordering mode of the transfer.
     */
    virtual void write_data(
        const void* src,
        tt_xy_pair core,
        uint64_t addr,
        size_t size,
        NocId noc_id,
        IoOrdering ordering = IoOrdering::STRICT) = 0;

    /**
     * @brief Reads data from a device core into a host buffer, suited for register and control transactions.
     *
     * Each register is accessed 32 bits wide, as the width overload does with RegisterAccessWidth::BITS32.
     *
     * @param dst Pointer to the destination host buffer.
     * @param core Target core coordinates.
     * @param addr Device address on the target core.
     * @param size Number of bytes to read.
     * @param noc_id NOC to route through.
     */
    virtual void read_ctrl(void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id) {
        read_ctrl(dst, core, addr, size, noc_id, RegisterAccessWidth::BITS32);
    }

    /**
     * @brief Writes host data to a device core, suited for register and control transactions.
     *
     * Each register is accessed 32 bits wide, as the width overload does with RegisterAccessWidth::BITS32.
     *
     * @param src Pointer to the source host memory.
     * @param core Target core coordinates.
     * @param addr Device address on the target core.
     * @param size Number of bytes to write.
     * @param noc_id NOC to route through.
     */
    virtual void write_ctrl(const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id) {
        write_ctrl(src, core, addr, size, noc_id, RegisterAccessWidth::BITS32);
    }

    /**
     * @brief Reads data from a device core into a host buffer, suited for register and control transactions.
     *
     * The transfer reaches the device as one access of the given width per register.
     *
     * @param dst Pointer to the destination host buffer.
     * @param core Target core coordinates.
     * @param addr Device address on the target core. Must be aligned to the access width.
     * @param size Number of bytes to read. Must be a multiple of the access width.
     * @param noc_id NOC to route through.
     * @param width Width of each register access.
     */
    virtual void read_ctrl(
        void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) = 0;

    /**
     * @brief Writes host data to a device core, suited for register and control transactions.
     *
     * The transfer reaches the device as one access of the given width per register.
     *
     * @param src Pointer to the source host memory.
     * @param core Target core coordinates.
     * @param addr Device address on the target core. Must be aligned to the access width.
     * @param size Number of bytes to write. Must be a multiple of the access width.
     * @param noc_id NOC to route through.
     * @param width Width of each register access.
     */
    virtual void write_ctrl(
        const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) = 0;

    /**
     * @brief Writes data to a range of cores via hardware multicast, if supported.
     *
     * Not all transports support hardware multicast. The caller must check the
     * return value to handle unsupported cases.
     *
     * @param src Pointer to the source host memory.
     * @param core_start First core in the multicast rectangle.
     * @param core_end Last core in the multicast rectangle.
     * @param addr Device address on each target core.
     * @param size Number of bytes to write.
     * @param noc_id NOC to route through.
     * @return true if the hardware performed the multicast; false if the caller
     *         must fall back to software unicast.
     */
    [[nodiscard]] virtual bool write_to_core_range(
        const void* src, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, size_t size, NocId noc_id) = 0;

    /**
     * @brief Returns the MMIO device ID, identifying both the device and its protocol instance.
     * @return int The MMIO device identifier.
     */
    virtual int get_mmio_id() = 0;
};

}  // namespace tt::umd
