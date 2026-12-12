// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"

namespace tt::umd {

class ArchitectureImplementation;
class SocArchDescriptor;

/**
 * The components a Grendel device runs on.
 *
 * Quasar is reached through the kernel driver's scalar accesses rather than through a mapped
 * translation window, so this model supplies a protocol built on those and declares the rest of
 * the transport interfaces absent. It is deliberately the smallest model that TTDevice can be
 * driven through: no BAR access, no DMA engine, no hang detection and no firmware, because the
 * driver exposes none of them for this architecture yet.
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
    ~GrendelTTDeviceModel() override;

    /**
     * A window served from the same scalar accesses the protocol uses, because the TLB path
     * TTDevice takes otherwise allocates a hardware mapping and this architecture exposes none.
     */
    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override;

    DeviceProtocol *get_device_protocol() override;
    DeviceFirmware *get_device_firmware() override;
    ArchitectureImplementation *get_architecture_impl() override;
    SocArchDescriptor *get_soc_arch_descriptor() override;

    /**
     * Null, so TTDevice reports reset as unavailable: UMD's RiscReset implementations address a
     * tile by coordinate, which a Quasar access does not carry, and how the host resets Quasar
     * RISCs is not settled yet.
     */
    RiscReset *get_risc_reset() override;

    /**
     * Null: the driver exposes no DMA path for this architecture yet, so the device cannot reach host memory.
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
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    // Must come before protocol_: the protocol owns the device, so this records it before the
    // ownership moves. Retained for the windows created here.
    PCIDevice *pci_device_ = nullptr;

    std::unique_ptr<DeviceProtocol> protocol_;
    std::unique_ptr<DeviceFirmware> device_firmware_;
};

}  // namespace tt::umd
