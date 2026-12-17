// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt_device/protocol/bus_transport.hpp"

namespace tt::umd {

class ArchitectureImplementation;
class SocArchDescriptor;

/**
 * The components a Grendel device runs on. The transport selects a constructor.
 *
 * Over the kernel driver, Quasar is reached through the driver's scalar accesses rather than through
 * a mapped translation window, so the model supplies a protocol built on those and declares the rest
 * of the transport interfaces absent. It is deliberately the smallest model that TTDevice can be
 * driven through: no BAR access, no DMA engine, no hang detection and no firmware, because the
 * driver exposes none of them for this architecture yet.
 *
 * Over a register endpoint (the emulator AXI command server, or JTAG), the model drives one chiplet
 * package: a protocol over one bus per chiplet, the package's chiplet-local address table, and reset
 * of the package's CCEs. It serves no I/O window.
 */
class GrendelTTDeviceModel : public TTDeviceModel {
public:
    /**
     * @param pci_device The device this model drives. Passed on to the protocol, which owns it.
     * @param mmio_id Identifies this device and its protocol instance.
     * @param soc_arch_descriptor Caller's descriptor, or nullptr for the architecture's own.
     * @throws error::RuntimeError if the descriptor names a `package`: a chiplet package over the
     *         kernel driver is not supported yet (select_address_table).
     */
    GrendelTTDeviceModel(
        std::unique_ptr<PCIDevice> pci_device,
        int mmio_id,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor);

#ifdef TT_UMD_BUILD_GRENDEL_JTAG
    /**
     * A chiplet package at a register endpoint, reached through chippy. Only in builds with
     * TT_UMD_BUILD_GRENDEL_JTAG.
     *
     * @param transport IODeviceType::AXI (the emulator AXI command server) or IODeviceType::JTAG.
     * @param endpoint Where the endpoint is and how to attach to it.
     * @param soc_arch_descriptor The package's descriptor; required, since there is no bus to probe.
     * @throws error::RuntimeError as the constructor below, and when the endpoint cannot be opened.
     */
    GrendelTTDeviceModel(
        IODeviceType transport,
        const EndpointDiscoveryOptions &endpoint,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor);
#endif

    /**
     * A chiplet package over the bus transports @p factory builds. The constructor above passes the
     * chippy-backed factory; tests pass one of their own.
     *
     * Selects the address table first (select_address_table), then checks @p endpoint
     * (validate_endpoint_options), then calls @p factory once with the resolved chain positions, so
     * nothing is opened for a refused descriptor or refused options.
     *
     * @throws error::RuntimeError if @p transport is neither AXI nor JTAG, if the descriptor is null,
     *         not QUASAR or names no `package`, if @p endpoint does not fit the transport and the
     *         package, or if a core of the package has no row in the selected table.
     */
    GrendelTTDeviceModel(
        IODeviceType transport,
        const EndpointDiscoveryOptions &endpoint,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor,
        const BusTransportFactory &factory);

    ~GrendelTTDeviceModel() override;

    /**
     * Over the kernel driver, a window served from the same scalar accesses the protocol uses,
     * because the TLB path TTDevice takes otherwise allocates a hardware mapping and this
     * architecture exposes none. Null over a register endpoint, which serves no I/O window.
     */
    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override;

    DeviceProtocol *get_device_protocol() override;
    DeviceFirmware *get_device_firmware() override;
    ArchitectureImplementation *get_architecture_impl() override;
    SocArchDescriptor *get_soc_arch_descriptor() override;

    /**
     * Over a register endpoint, the reset of the package's CCEs. Null over the kernel driver, so
     * TTDevice reports reset as unavailable: UMD's RiscReset implementations address a tile by
     * coordinate, which a Quasar access does not carry, and how the host resets Quasar RISCs is not
     * settled yet.
     */
    RiscReset *get_risc_reset() override;

    /**
     * Null: neither the driver nor a register endpoint gives this architecture a path to host memory.
     */
    SystemMemoryAllocator *get_system_memory_allocator() override;

    /**
     * Quasar's NOC carries no coordinate: the ATT decodes a flat address into a destination tile
     * and a tile-local offset, so a caller's coordinate has to be folded into the address before
     * the access is issued. Offering the resolver is what asks TTDevice to do that.
     */
    const att::EndpointResolver *get_endpoint_resolver() const override;
    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override;

private:
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor_;
    // Built from the table select_address_table picks, right after the descriptor is resolved and
    // before anything else is built, so a refused descriptor throws first. Built once because
    // inverting the endpoint tables into a coordinate lookup is not free.
    att::EndpointResolver endpoint_resolver_;
    // The registry entry of the descriptor's `package`. Must come after endpoint_resolver_, whose
    // table selection refuses a descriptor without one. Null over the kernel driver.
    const att::PackageMaps *package_ = nullptr;
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    // Must come before protocol_: the protocol owns the device, so this records it before the
    // ownership moves. Retained for the windows created here. Null over a register endpoint.
    PCIDevice *pci_device_ = nullptr;

    std::unique_ptr<DeviceProtocol> protocol_;
    std::unique_ptr<DeviceFirmware> device_firmware_;
    // Must come after protocol_ and endpoint_resolver_, which it borrows. Null over the kernel driver.
    std::unique_ptr<RiscReset> risc_reset_;
};

}  // namespace tt::umd
