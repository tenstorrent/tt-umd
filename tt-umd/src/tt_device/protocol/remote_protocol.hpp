/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "tt-umd/tt_device/ethernet_broadcast.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/tt_device/protocol/remote_interface.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

class RemoteCommunication;

/**
 * RemoteProtocol implements DeviceProtocol and RemoteInterface for remote/Ethernet-connected devices.
 *
 * Wraps a RemoteCommunication object and delegates I/O operations through it.
 */
class RemoteProtocol : public DeviceProtocol, public RemoteInterface {
public:
    explicit RemoteProtocol(std::unique_ptr<RemoteCommunication> remote_communication);

    ~RemoteProtocol() override = default;

    // DeviceProtocol interface.
    void write_data(
        const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void read_data(
        void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    using DeviceProtocol::read_ctrl;
    using DeviceProtocol::write_ctrl;
    void write_ctrl(
        const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width)
        override;
    void read_ctrl(
        void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;
    bool write_to_core_range(
        const void* mem_ptr, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, size_t size, NocId noc_id)
        override;
    int get_mmio_id() override;

    // RemoteInterface.
    RemoteCommunication* get_remote_communication() override;
    void wait_for_non_mmio_flush(NocId noc_id = NocId::DEFAULT_NOC) override;

private:
    std::unique_ptr<RemoteCommunication> remote_communication_;
    std::unique_ptr<EthernetBroadcast> ethernet_broadcast_;
};

}  // namespace tt::umd
