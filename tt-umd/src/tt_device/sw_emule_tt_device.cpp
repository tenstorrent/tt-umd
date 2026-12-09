// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/sw_emule_tt_device.hpp"

#include <memory>
#include <utility>

#include "tt-umd/soc_descriptor.hpp"
#include "tt_device/sw_emule_device_memory.hpp"
#include "tt_device_model/sw_emule_tt_device_model.hpp"

namespace tt::umd {

SWEmuleTTDevice::SWEmuleTTDevice(std::unique_ptr<SWEmuleTTDeviceModel> model, const SocDescriptor& soc_descriptor) :
    TTDevice(std::move(model)) {
    set_soc_descriptor(soc_descriptor);
}

SWEmuleTTDevice::~SWEmuleTTDevice() = default;

void SWEmuleTTDevice::advance_device_execution() { SWEmuleDeviceMemory::advance_execution(); }

}  // namespace tt::umd
