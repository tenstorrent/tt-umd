// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt_device/firmware/simulation_device_firmware.hpp"

namespace tt::umd {

// An emulated chip runs no management firmware either, but its translation and harvesting come from the SoC
// descriptor it was built with, so the device and its descriptor agree.
class SWEmuleDeviceFirmware final : public SimulationDeviceFirmware {
public:
    explicit SWEmuleDeviceFirmware(const SocDescriptor& soc_descriptor) :
        SimulationDeviceFirmware(soc_descriptor.get_arch()),
        chip_info_{
            .noc_translation_enabled = soc_descriptor.get_noc_translation_enabled(),
            .harvesting_masks = soc_descriptor.get_harvesting_masks()} {}

    bool get_noc_translation_enabled([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        return chip_info_.noc_translation_enabled;
    }

    ChipInfo get_chip_info([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override { return chip_info_; }

private:
    const ChipInfo chip_info_;
};

}  // namespace tt::umd
