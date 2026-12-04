// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The per-architecture choice of device model. An IP client with its own variant of an
// architecture provides its own file in place of this one.

#include "tt_device/tt_device_arch_factory.hpp"

#include <fmt/format.h>

#include <memory>
#include <utility>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device_model/blackhole_tt_device_model.hpp"
#include "tt_device_model/grendel_tt_device_model.hpp"
#include "tt_device_model/wormhole_tt_device_model.hpp"

namespace tt::umd {

std::unique_ptr<TTDeviceModel> create_pcie_tt_device_model(
    int device_number, bool use_safe_api, const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor) {
    auto pci_device = std::make_unique<PCIDevice>(device_number);
    const tt::ARCH arch = pci_device->get_arch();

    switch (arch) {
        case ARCH::WORMHOLE_B0:
            return std::make_unique<WormholeTTDeviceModel>(std::move(pci_device), use_safe_api, soc_arch_descriptor);
        case ARCH::BLACKHOLE:
            return std::make_unique<BlackholeTTDeviceModel>(std::move(pci_device), use_safe_api, soc_arch_descriptor);
        case ARCH::QUASAR:
            // Quasar has no window for userspace to map, so the driver performs each access and
            // there is no safe/unsafe pair of paths to choose between.
            return std::make_unique<GrendelTTDeviceModel>(std::move(pci_device), device_number, soc_arch_descriptor);
        default:
            UMD_THROW(
                error::RuntimeError,
                fmt::format("Creating TTDevice is not supported for {} architecture.", arch_to_str(arch)));
    }
}

}  // namespace tt::umd
