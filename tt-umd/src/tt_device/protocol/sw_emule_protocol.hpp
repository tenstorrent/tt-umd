// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>

#include "tt-umd/tt_device/protocol/device_protocol.hpp"

namespace tt::umd {

class SWEmuleDeviceMemory;

// Reaches the emulated chip's memory directly. Every emulated store is ordered, so a relaxed request is served as a
// strict one, and there is no hardware multicast.
class SWEmuleProtocol final : public DeviceProtocol {
public:
    explicit SWEmuleProtocol(SWEmuleDeviceMemory& memory) : memory_(memory) {}

    void read_data(void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void write_data(
        const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    using DeviceProtocol::read_ctrl;
    using DeviceProtocol::write_ctrl;
    void read_ctrl(
        void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;
    void write_ctrl(
        const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;

    [[nodiscard]] bool write_to_core_range(const void*, tt_xy_pair, tt_xy_pair, uint64_t, size_t, NocId) override {
        return false;
    }

    int get_mmio_id() override { return -1; }

private:
    SWEmuleDeviceMemory& memory_;
};

}  // namespace tt::umd
