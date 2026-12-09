// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/tt_device/tt_device.hpp"

namespace tt::umd {

class SocDescriptor;
class SWEmuleTTDeviceModel;

// A chip tt-emule emulates in this process, reached through the same TTDevice paths as silicon. Its model owns the
// emulated memory.
class SWEmuleTTDevice : public TTDevice {
public:
    SWEmuleTTDevice(std::unique_ptr<SWEmuleTTDeviceModel> model, const SocDescriptor& soc_descriptor);
    ~SWEmuleTTDevice() override;

    // A host polling the device lets the emulated chip run, as a simulator's clock does.
    void advance_device_execution() override;
};

}  // namespace tt::umd
