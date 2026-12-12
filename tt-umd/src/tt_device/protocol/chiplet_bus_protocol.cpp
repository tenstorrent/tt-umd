// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/chiplet_bus_protocol.hpp"

#include <fmt/format.h>

#include <cstring>
#include <utility>

#include "tt-umd/utils/error.hpp"

namespace tt::umd {

// Names are prefixed: a unity build merges this anonymous namespace with those of its batch.
namespace {

constexpr size_t CHIPLET_BUS_WORD = sizeof(uint32_t);

void chiplet_bus_validate_target(tt_xy_pair core, NocId noc_id) {
    UMD_ASSERT(
        core.x == 0 && core.y == 0,
        error::RuntimeError,
        fmt::format(
            "A chiplet package address already names its target, so it travels with no coordinate; core ({}, {}) "
            "cannot be honoured.",
            core.x,
            core.y));
    UMD_ASSERT(
        noc_id == NocId::NOC0,
        error::RuntimeError,
        fmt::format("A chiplet bus is reached through NOC0 only, not {}.", noc_to_str(noc_id)));
}

void chiplet_bus_validate_data(tt_xy_pair core, uint64_t addr, NocId noc_id) {
    chiplet_bus_validate_target(core, noc_id);
    UMD_ASSERT(
        addr % CHIPLET_BUS_WORD == 0,
        error::RuntimeError,
        fmt::format("Address {:#x} is not aligned to a {} byte word.", addr, CHIPLET_BUS_WORD));
}

void chiplet_bus_validate_ctrl(tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    chiplet_bus_validate_target(core, noc_id);
    const size_t access = register_access_size(width);
    UMD_ASSERT(
        size != 0 && size % access == 0,
        error::RuntimeError,
        fmt::format("A {} byte control transfer is not a whole number of {} byte registers.", size, access));
    UMD_ASSERT(
        addr % access == 0,
        error::RuntimeError,
        fmt::format("Address {:#x} is not aligned to a {} byte register.", addr, access));
}

}  // namespace

ChipletBusProtocol::ChipletBusProtocol(ChipletRouter router) : router_(std::move(router)) {}

void ChipletBusProtocol::read_locked(void* dst, uint64_t addr, size_t size) {
    const size_t whole = size - size % CHIPLET_BUS_WORD;
    if (whole != 0) {
        router_.read(addr, dst, whole);
    }
    if (whole != size) {
        uint32_t word = 0;
        router_.read(addr + whole, &word, sizeof(word));
        std::memcpy(static_cast<uint8_t*>(dst) + whole, &word, size - whole);
    }
}

void ChipletBusProtocol::write_locked(const void* src, uint64_t addr, size_t size) {
    const size_t whole = size - size % CHIPLET_BUS_WORD;
    if (whole != 0) {
        router_.write(addr, src, whole);
    }
    if (whole != size) {
        uint32_t word = 0;
        router_.read(addr + whole, &word, sizeof(word));
        std::memcpy(&word, static_cast<const uint8_t*>(src) + whole, size - whole);
        router_.write(addr + whole, &word, sizeof(word));
    }
}

void ChipletBusProtocol::read_data(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    chiplet_bus_validate_data(core, addr, noc_id);
    const std::lock_guard<std::mutex> lock(mutex_);
    read_locked(dst, addr, size);
}

void ChipletBusProtocol::write_data(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    chiplet_bus_validate_data(core, addr, noc_id);
    const std::lock_guard<std::mutex> lock(mutex_);
    write_locked(src, addr, size);
}

void ChipletBusProtocol::read_ctrl(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    chiplet_bus_validate_ctrl(core, addr, size, noc_id, width);
    const std::lock_guard<std::mutex> lock(mutex_);
    read_locked(dst, addr, size);
}

void ChipletBusProtocol::write_ctrl(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    chiplet_bus_validate_ctrl(core, addr, size, noc_id, width);
    const std::lock_guard<std::mutex> lock(mutex_);
    write_locked(src, addr, size);
}

bool ChipletBusProtocol::write_to_core_range(
    [[maybe_unused]] const void* src,
    [[maybe_unused]] tt_xy_pair core_start,
    [[maybe_unused]] tt_xy_pair core_end,
    [[maybe_unused]] uint64_t addr,
    [[maybe_unused]] size_t size,
    [[maybe_unused]] NocId noc_id) {
    return false;
}

int ChipletBusProtocol::get_mmio_id() { return 0; }

}  // namespace tt::umd
