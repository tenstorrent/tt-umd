// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt_device/firmware/simulation_device_firmware.hpp"

namespace tt::umd {

// An emulated chip runs no management firmware either, so it reports the translation and harvesting of the SoC
// descriptor it was built with.
class SWEmuleDeviceFirmware final : public SimulationDeviceFirmware {
public:
    explicit SWEmuleDeviceFirmware(const SocDescriptor& soc_descriptor) :
        SimulationDeviceFirmware(ChipInfo{
            .noc_translation_enabled = soc_descriptor.get_noc_translation_enabled(),
            .harvesting_masks = soc_descriptor.get_harvesting_masks()}) {}
};

}  // namespace tt::umd
