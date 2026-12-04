// SPDX-FileCopyrightText: (c) 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The per-architecture built-in SoC description. An IP client with its own variant of an
// architecture provides its own file in place of this one.

#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

void SocArchDescriptor::load_from_arch() {
    switch (arch_) {
        case tt::ARCH::WORMHOLE_B0:
            grid_size_ = wormhole::GRID_SIZE;
            tensix_cores_ = wormhole::TENSIX_CORES_NOC0;
            dram_cores_ = wormhole::DRAM_CORES_NOC0;
            eth_cores_ = wormhole::ETH_CORES_NOC0;
            firmware_cores_ = wormhole::ARC_CORES_NOC0;
            pcie_cores_ = wormhole::PCIE_CORES_NOC0;
            router_cores_ = wormhole::ROUTER_CORES_NOC0;
            security_cores_ = wormhole::SECURITY_CORES_NOC0;
            l2cpu_cores_ = wormhole::L2CPU_CORES_NOC0;
            worker_l1_size_ = wormhole::TENSIX_L1_SIZE;
            eth_l1_size_ = wormhole::ETH_L1_SIZE;
            dram_bank_size_ = wormhole::DRAM_BANK_SIZE;
            noc0_x_to_noc1_x_ = wormhole::NOC0_X_TO_NOC1_X;
            noc0_y_to_noc1_y_ = wormhole::NOC0_Y_TO_NOC1_Y;
            break;
        case tt::ARCH::BLACKHOLE:
            grid_size_ = blackhole::GRID_SIZE;
            tensix_cores_ = blackhole::TENSIX_CORES_NOC0;
            dram_cores_ = blackhole::DRAM_CORES_NOC0;
            eth_cores_ = blackhole::ETH_CORES_NOC0;
            firmware_cores_ = blackhole::ARC_CORES_NOC0;
            pcie_cores_ = blackhole::PCIE_CORES_NOC0;
            router_cores_ = blackhole::ROUTER_CORES_NOC0;
            security_cores_ = blackhole::SECURITY_CORES_NOC0;
            l2cpu_cores_ = blackhole::L2CPU_CORES_NOC0;
            worker_l1_size_ = blackhole::TENSIX_L1_SIZE;
            eth_l1_size_ = blackhole::ETH_L1_SIZE;
            dram_bank_size_ = blackhole::DRAM_BANK_SIZE;
            noc0_x_to_noc1_x_ = blackhole::NOC0_X_TO_NOC1_X;
            noc0_y_to_noc1_y_ = blackhole::NOC0_Y_TO_NOC1_Y;
            break;
        case tt::ARCH::QUASAR:
            grid_size_ = grendel::GRID_SIZE;
            tensix_cores_ = grendel::TENSIX_CORES_NOC0;
            dram_cores_ = grendel::DRAM_CORES_NOC0;
            eth_cores_ = grendel::ETH_CORES_NOC0;
            firmware_cores_ = grendel::ARC_CORES_NOC0;
            pcie_cores_ = grendel::PCIE_CORES_NOC0;
            router_cores_ = grendel::ROUTER_CORES_NOC0;
            security_cores_ = grendel::SECURITY_CORES_NOC0;
            l2cpu_cores_ = grendel::L2CPU_CORES_NOC0;
            dispatch_cores_ = grendel::DISPATCH_CORES_NOC0;
            worker_l1_size_ = grendel::TENSIX_L1_SIZE;
            eth_l1_size_ = grendel::ETH_L1_SIZE;
            dram_bank_size_ = grendel::DRAM_BANK_SIZE;
            noc0_x_to_noc1_x_ = grendel::NOC0_X_TO_NOC1_X;
            noc0_y_to_noc1_y_ = grendel::NOC0_Y_TO_NOC1_Y;
            break;
        default:
            UMD_THROW(error::RuntimeError, "Invalid architecture for creating SocArchDescriptor.");
    }
}

}  // namespace tt::umd
