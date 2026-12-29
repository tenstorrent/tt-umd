// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_qsr1_att_map.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"

namespace tt::umd {

class ArchitectureImplementation;
class KmdDeviceLocks;
class KmdProtocol;
class SocArchDescriptor;

/**
 * The components a Grendel device runs on.
 *
 * Quasar is reached through the kernel driver's scalar accesses rather than through a mapped
 * translation window, so this model supplies a protocol built on those. The device is a PCIe
 * function, so the same protocol serves its PCIe interface. It is deliberately the smallest model
 * that TTDevice can be driven through: no BAR register access, no DMA engine, no hang detection
 * and no firmware lifecycle, because the driver exposes none of them for this architecture yet.
 * The one firmware-published state it reads is the SMC firmware's telemetry table.
 */
class GrendelTTDeviceModel : public TTDeviceModel {
public:
    /**
     * @param pci_device The device this model drives. Passed on to the protocol, which owns it.
     * @param mmio_id Identifies this device and its protocol instance.
     * @param soc_arch_descriptor Caller's descriptor, or nullptr for the architecture's own.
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
     * Reads the telemetry the SMC firmware of the package's Keraunos I/O chiplet publishes. Never
     * null: until the firmware has published its table, the reader reports every tag as unavailable.
     */
    FirmwareTelemetryReader *get_firmware_telemetry_reader() override;

    /**
     * Null, so TTDevice reports reset as unavailable: UMD's RiscReset implementations address a
     * tile by coordinate, which a Quasar access does not carry, and how the host resets Quasar
     * RISCs is not settled yet.
     */
    RiscReset *get_risc_reset() override;

    DeviceLocks *get_device_locks() override;

    /** The protocol's, so the device reports a PCIe transport; its BAR register accesses throw. */
    PcieInterface *get_pcie_interface() override;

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
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    // Must come before protocol_: the protocol owns the device, so this records it before the
    // ownership moves. Retained for the windows created here.
    PCIDevice *pci_device_ = nullptr;
    std::unique_ptr<KmdDeviceLocks> device_locks_;

    std::unique_ptr<KmdProtocol> protocol_;
    std::unique_ptr<DeviceFirmware> device_firmware_;
    std::unique_ptr<FirmwareTelemetryReader> telemetry_reader_;

    // The qsr.s1 programming, which is the Quasar instance's own; see grendel_qsr1_att_map.hpp.
    // Built once because inverting the endpoint tables into a coordinate lookup is not free.
    att::EndpointResolver endpoint_resolver_{att::GRENDEL_QSR1_MAP};
};

}  // namespace tt::umd
