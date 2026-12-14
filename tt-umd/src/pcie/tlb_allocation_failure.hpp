// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>

namespace tt::umd {

class PCIDevice;

// Error message for a failed KMD TLB allocation on pci_device: the cause, the likely reason the TLBs ran out, and
// the other processes holding the device open.
std::string describe_tlb_allocation_failure(const PCIDevice &pci_device, const std::string &cause);

}  // namespace tt::umd
