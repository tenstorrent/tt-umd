// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

namespace tt::umd {

class SocDescriptor;
class TTDevice;
class TTDeviceModel;

// A device that never initializes over ARC, emulated or simulated, is handed its SoC descriptor instead.
std::unique_ptr<TTDevice> create_tt_device_with_soc_descriptor(
    std::unique_ptr<TTDeviceModel> model, const SocDescriptor& soc_descriptor);

}  // namespace tt::umd
