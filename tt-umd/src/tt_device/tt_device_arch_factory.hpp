// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"

namespace tt::umd {

/**
 * @brief Opens the locally attached PCIe device `device_number` and builds the model for the
 * architecture it reports.
 *
 * @param use_safe_api Enables the I/O API that recovers from SIGBUS, where the architecture has one.
 * @param soc_arch_descriptor Architecture descriptor to build with; the architecture's own is used
 * when none is given.
 */
std::unique_ptr<TTDeviceModel> create_pcie_tt_device_model(
    int device_number, bool use_safe_api, const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor);

}  // namespace tt::umd
