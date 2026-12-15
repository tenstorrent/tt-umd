// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>

#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {
class DeviceProtocol;
class PcieInterface;
class RemoteInterface;

/**
 * @brief Access to one of the Wormhole ARC address windows.
 *
 * The ARC tile exposes several windows that differ only in where they sit and whether they hold
 * registers or memory; how an access reaches them is the same for all of them. This holds that
 * common routing and takes the differences as a Config, so a window is added by naming its
 * constants rather than by copying the class.
 *
 * A single access goes over the NOC when the device is reached remotely, and otherwise through the
 * PCIe BAR. Callers pass the ARC core coordinate and the NOC to route over, so this holds no NOC
 * state of its own.
 *
 * The interfaces are non-owning and must outlive this object. This is the only copy of the APB
 * routing; the firmware component reaches it directly.
 */
class WormholeArcWindow {
public:
    /**
     * @brief What a window holds, which is what the remote route has to match.
     *
     * This only selects the remote route's access kind: the PCIe BAR maps every window the same way.
     */
    enum class Content : uint8_t {
        /** Registers, reached over the protocol's register path. */
        REGISTERS,
        /** Memory, reached over the protocol's data path when remote. */
        MEMORY,
    };

    /**
     * @brief Where one window sits and what it holds.
     */
    struct Config {
        const char* name;
        uint64_t noc_base_address;
        uint32_t bar0_offset_start;
        uint32_t size_bytes;
        Content content;
    };

    /**
     * @brief Builds access to the ARC APB register window over one communication protocol.
     * @param device_protocol Protocol to issue NOC accesses through. Required.
     * @param pcie_interface BAR access, when the device is reached over PCIe.
     * @param remote_interface Ethernet access, when the device is reached through a gateway.
     *
     * Exactly one of the two transport interfaces must be given: which one is present is how the
     * route is picked, and a TTDevice is built for exactly one communication protocol.
     */
    static WormholeArcWindow arc_apb(
        DeviceProtocol* device_protocol, PcieInterface* pcie_interface, RemoteInterface* remote_interface);

    /**
     * @brief Builds access to the ARC CSM memory window over one communication protocol.
     * @param device_protocol Protocol to issue NOC accesses through. Required.
     * @param pcie_interface BAR access, when the device is reached over PCIe.
     * @param remote_interface Ethernet access, when the device is reached through a gateway.
     *
     * Same transport rule as arc_apb(). CSM holds memory rather than registers, so a remote access
     * takes the data path.
     *
     * Blackhole has no counterpart: BlackholeTTDevice's CSM accessors only ever threw, so there
     * was nothing to extract there.
     */
    static WormholeArcWindow arc_csm(
        DeviceProtocol* device_protocol, PcieInterface* pcie_interface, RemoteInterface* remote_interface);

    /**
     * @brief Reads from the window.
     * @param mem_ptr Destination buffer.
     * @param arc_addr_offset Offset into the window. The whole transfer has to fit inside it, so the
     * largest valid offset is the window size less size.
     * @param size Bytes to read. The remote path honors any size; the BAR path reads one word and
     * rejects anything other than sizeof(uint32_t) rather than silently widening.
     * @param arc_core NOC coordinate of the ARC core, resolved for noc_id. Used by the remote route.
     * @param noc_id NOC to route through. Used by the remote route.
     */
    void read(void* mem_ptr, uint64_t arc_addr_offset, size_t size, tt_xy_pair arc_core, NocId noc_id);

    /**
     * @brief Writes to the window.
     * @param mem_ptr Source buffer.
     * @param arc_addr_offset Offset into the window. The whole transfer has to fit inside it, so the
     * largest valid offset is the window size less size.
     * @param size Bytes to write. The remote path honors any size; the BAR path writes one word and
     * rejects anything other than sizeof(uint32_t) rather than silently widening.
     * @param arc_core NOC coordinate of the ARC core, resolved for noc_id. Used by the remote route.
     * @param noc_id NOC to route through. Used by the remote route.
     */
    void write(const void* mem_ptr, uint64_t arc_addr_offset, size_t size, tt_xy_pair arc_core, NocId noc_id);

private:
    WormholeArcWindow(
        const Config& config,
        DeviceProtocol* device_protocol,
        PcieInterface* pcie_interface,
        RemoteInterface* remote_interface);

    void check_access(uint64_t arc_addr_offset, size_t size) const;

    Config config_;
    // All non-owning; they belong to the component that owns this object and must outlive it.
    DeviceProtocol* device_protocol_ = nullptr;
    PcieInterface* pcie_interface_ = nullptr;
    RemoteInterface* remote_interface_ = nullptr;
};

}  // namespace tt::umd
