// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device_model/grendel_tt_device_model.hpp"

#include <fmt/format.h>

#include <cstdint>
#include <utility>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "io_window/kmd_noc_window.hpp"
#include "soc_arch_descriptor_resolver.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/package_layout.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/tt_device/reset/risc_reset.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/endpoint_options.hpp"
#include "tt_device/firmware/grendel_device_firmware.hpp"
#include "tt_device/protocol/chiplet_bus_protocol.hpp"
#include "tt_device/protocol/chiplet_router.hpp"
#include "tt_device/protocol/kmd_protocol.hpp"
#include "tt_device/reset/cce_risc_reset.hpp"
#include "tt_device/reset/package_risc_reset.hpp"
#include "tt_device_model/grendel_table_selection.hpp"

#ifdef TT_UMD_BUILD_GRENDEL_JTAG
#include "tt_device/protocol/chippy_bus_transports.hpp"
#endif

namespace tt::umd {

// Names are prefixed: a unity build merges this anonymous namespace with those of its batch.
namespace {

std::shared_ptr<SocArchDescriptor> grendel_endpoint_descriptor(
    IODeviceType transport, const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) {
    UMD_ASSERT(
        transport == IODeviceType::AXI || transport == IODeviceType::JTAG,
        error::RuntimeError,
        fmt::format(
            "A Grendel endpoint device is reached over AXI or JTAG, not {}.", DeviceTypeToString.at(transport)));
    UMD_ASSERT(
        soc_arch_descriptor != nullptr,
        error::RuntimeError,
        "A Grendel endpoint device needs a SoC descriptor: an endpoint has no bus to probe an architecture from.");
    return resolve_soc_arch_descriptor<tt::ARCH::QUASAR>(soc_arch_descriptor);
}

// The role's endpoint table is searched directly: resolving through the resolver would fall back to
// the core type's default role when the table lacks this one or its core-local range.
void grendel_require_row(
    const att::MapData &map,
    tt_xy_pair handle,
    CoreType core_type,
    att::WindowClass role,
    const char *role_name,
    bool reached_by_local_range) {
    const size_t index = static_cast<size_t>(role);
    const att::Table<uint16_t> &rows = map.endpoint_words[index];
    const auto word =
        static_cast<uint16_t>(((handle.y + map.package_offset_y) << 6) | (handle.x + map.package_offset_x));
    bool found = false;
    for (uint32_t row = 0; row < rows.size() && !found; ++row) {
        found = rows[row] == word;
    }
    UMD_ASSERT(
        found,
        error::RuntimeError,
        fmt::format(
            "{} core ({}, {}) has no row in the {} role of the selected address table.",
            to_str(core_type),
            handle.x,
            handle.y,
            role_name));
    UMD_ASSERT(
        !reached_by_local_range || map.local_range[index].size != 0,
        error::RuntimeError,
        fmt::format(
            "The selected address table declares no core-local range for the {} role, which {} core ({}, {}) needs.",
            role_name,
            to_str(core_type),
            handle.x,
            handle.y));
}

// Every DRAM and eth handle, and every SMC handle bound to a DRAM chiplet, must be addressable in each
// role its core type reaches. A descriptor that classified as its package meets this with the
// shipped tables, so a failure here means the table and the layout rule disagree.
void grendel_require_rows(const att::MapData &map, const PackageLayout &layout) {
    for (const DramChipletInfo &dram_chiplet : layout.dram_chiplets) {
        grendel_require_row(map, dram_chiplet.smc, CoreType::ARC, att::WindowClass::FULL_TILE, "FULL_TILE", false);
        for (const tt_xy_pair &cce : dram_chiplet.cce) {
            grendel_require_row(map, cce, CoreType::DRAM, att::WindowClass::DRAM, "DRAM", false);
            grendel_require_row(map, cce, CoreType::DRAM, att::WindowClass::DRAM_CCE_L1, "DRAM_CCE_L1", true);
            grendel_require_row(map, cce, CoreType::DRAM, att::WindowClass::DRAM_CCE_CTRL, "DRAM_CCE_CTRL", true);
        }
    }
    if (layout.ethernet_chiplet.has_value()) {
        for (const EthernetChipletCce &cce : layout.ethernet_chiplet->cces) {
            grendel_require_row(map, cce.core, CoreType::ETH, att::WindowClass::ETH_CCE_L1, "ETH_CCE_L1", false);
            grendel_require_row(map, cce.core, CoreType::ETH, att::WindowClass::ETH_CCE_CTRL, "ETH_CCE_CTRL", true);
        }
    }
}

// Everything that can refuse the device runs before the factory, which opens the connection.
std::unique_ptr<DeviceProtocol> grendel_endpoint_protocol(
    IODeviceType transport,
    const EndpointDiscoveryOptions &endpoint,
    const SocArchDescriptor &descriptor,
    const att::PackageMaps &package,
    const att::EndpointResolver &resolver,
    const BusTransportFactory &factory) {
    validate_endpoint_options(transport, endpoint, package);
    const std::vector<uint32_t> chain_positions = resolve_chain_positions(transport, endpoint, package);
    grendel_require_rows(resolver.map(), descriptor.get_package_layout());
    UMD_ASSERT(factory != nullptr, error::RuntimeError, "A Grendel endpoint device needs a bus transport factory.");
    return std::make_unique<ChipletBusProtocol>(
        ChipletRouter(factory(transport, endpoint, package, chain_positions), package));
}

}  // namespace

GrendelTTDeviceModel::GrendelTTDeviceModel(
    std::unique_ptr<PCIDevice> pci_device, int mmio_id, const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) :
    soc_arch_descriptor_(resolve_soc_arch_descriptor<tt::ARCH::QUASAR>(soc_arch_descriptor)),
    endpoint_resolver_(select_address_table(*soc_arch_descriptor_, IODeviceType::PCIe)),
    architecture_impl_(ArchitectureImplementation::create(tt::ARCH::QUASAR)),
    pci_device_(pci_device.get()),
    protocol_(std::make_unique<KmdProtocol>(std::move(pci_device), mmio_id)),
    device_firmware_(std::make_unique<GrendelDeviceFirmware>()) {}

#ifdef TT_UMD_BUILD_GRENDEL_JTAG
GrendelTTDeviceModel::GrendelTTDeviceModel(
    IODeviceType transport,
    const EndpointDiscoveryOptions &endpoint,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) :
    GrendelTTDeviceModel(transport, endpoint, soc_arch_descriptor, make_chippy_bus_transports) {}
#endif

// select_address_table has refused a descriptor without `package` by the time the registry entry is
// looked up, so the name is present.
GrendelTTDeviceModel::GrendelTTDeviceModel(
    IODeviceType transport,
    const EndpointDiscoveryOptions &endpoint,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor,
    const BusTransportFactory &factory) :
    soc_arch_descriptor_(grendel_endpoint_descriptor(transport, soc_arch_descriptor)),
    endpoint_resolver_(select_address_table(*soc_arch_descriptor_, transport)),
    package_(&att::find_package_maps(*soc_arch_descriptor_->get_package_name())),
    architecture_impl_(ArchitectureImplementation::create(tt::ARCH::QUASAR)),
    protocol_(
        grendel_endpoint_protocol(transport, endpoint, *soc_arch_descriptor_, *package_, endpoint_resolver_, factory)),
    device_firmware_(std::make_unique<GrendelDeviceFirmware>()) {
    risc_reset_ = std::make_unique<PackageRiscReset>(
        soc_arch_descriptor_.get(),
        std::make_unique<CceRiscReset>(protocol_.get(), &endpoint_resolver_, soc_arch_descriptor_.get()),
        nullptr);
}

GrendelTTDeviceModel::~GrendelTTDeviceModel() = default;

// The window borrows the device the protocol owns: both issue their accesses over the same driver
// handle, and this model outlives the windows it hands out. It has nothing weaker than Strict to offer,
// so ordering is not passed on.
std::unique_ptr<IoWindow> GrendelTTDeviceModel::create_io_window(
    TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) {
    if (pci_device_ == nullptr) {
        return nullptr;
    }
    return std::make_unique<KmdNocWindow>(pci_device_, target, host.size);
}

DeviceProtocol *GrendelTTDeviceModel::get_device_protocol() { return protocol_.get(); }

DeviceFirmware *GrendelTTDeviceModel::get_device_firmware() { return device_firmware_.get(); }

ArchitectureImplementation *GrendelTTDeviceModel::get_architecture_impl() { return architecture_impl_.get(); }

SocArchDescriptor *GrendelTTDeviceModel::get_soc_arch_descriptor() { return soc_arch_descriptor_.get(); }

RiscReset *GrendelTTDeviceModel::get_risc_reset() { return risc_reset_.get(); }

SystemMemoryAllocator *GrendelTTDeviceModel::get_system_memory_allocator() { return nullptr; }

const att::EndpointResolver *GrendelTTDeviceModel::get_endpoint_resolver() const { return &endpoint_resolver_; }

std::shared_ptr<SocArchDescriptor> GrendelTTDeviceModel::get_shared_soc_arch_descriptor() {
    return soc_arch_descriptor_;
}

}  // namespace tt::umd
