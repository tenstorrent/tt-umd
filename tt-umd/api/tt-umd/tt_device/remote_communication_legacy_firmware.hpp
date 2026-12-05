// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstdint>
#include <set>
#include <unordered_set>
#include <vector>

#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/timeouts.hpp"

namespace tt::umd {

class HostMemChannels;
class TTDevice;

class RemoteCommunicationLegacyFirmware : public RemoteCommunication {
public:
    RemoteCommunicationLegacyFirmware(
        TTDevice* local_tt_device,
        EthCoord target_chip,
        const HostMemChannels* host_mem_channels = nullptr,
        bool shared_across_processes = true);

    void read_non_mmio(
        tt_xy_pair target_core,
        void* dest,
        uint64_t core_src,
        uint32_t size_in_bytes,
        NocId transport_noc = NocId::DEFAULT_NOC,
        NocId target_noc = NocId::DEFAULT_NOC,
        const std::chrono::milliseconds timeout_ms = timeout::NON_MMIO_RW_TIMEOUT) override;

    void write_to_non_mmio(
        tt_xy_pair target_core,
        const void* src,
        uint64_t core_dest,
        uint32_t size_in_bytes,
        NocId transport_noc = NocId::DEFAULT_NOC,
        NocId target_noc = NocId::DEFAULT_NOC,
        const std::chrono::milliseconds timeout_ms = timeout::NON_MMIO_RW_TIMEOUT) override;

    void broadcast_to_non_mmio(
        const void* src,
        uint64_t core_dest,
        uint32_t size_in_bytes,
        std::vector<int> broadcast_header,
        NocId transport_noc = NocId::DEFAULT_NOC,
        NocId target_noc = NocId::DEFAULT_NOC,
        const std::chrono::milliseconds timeout_ms = timeout::NON_MMIO_RW_TIMEOUT) override;

    void wait_for_non_mmio_flush(
        NocId transport_noc = NocId::DEFAULT_NOC,
        const std::chrono::milliseconds timeout_ms = timeout::NON_MMIO_RW_TIMEOUT) override;

    std::optional<EthCoord> get_target_eth_coord() override;

private:
    // Unicast and broadcast share the command queue protocol; target_core is unused for broadcast.
    void write_to_non_mmio_impl(
        tt_xy_pair target_core,
        const void* src,
        uint64_t core_dest,
        uint32_t size_in_bytes,
        NocId transport_noc,
        NocId target_noc,
        bool broadcast,
        std::vector<int> broadcast_header,
        const std::chrono::milliseconds timeout_ms);

    // The firmware's routing buffers live in host memory channel 0, which is only usable while it is mapped.
    bool is_host_dram_mapped() const;

    EthCoord target_chip;
    bool large_transfer_warning_printed_ = false;

    const DriverHostAddressParams host_address_params_;
    const DriverEthInterfaceParams eth_interface_params_;
    const DriverNocParams noc_params_;
};

}  // namespace tt::umd
