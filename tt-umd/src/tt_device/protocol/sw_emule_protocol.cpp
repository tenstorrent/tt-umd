// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/sw_emule_protocol.hpp"

#include <cstddef>
#include <cstdint>

#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/sw_emule_device_memory.hpp"

namespace tt::umd {

void SWEmuleProtocol::read_data(void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering) {
    memory_.read(core, noc_id, addr, dst, size);
}

void SWEmuleProtocol::write_data(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering) {
    memory_.write(core, noc_id, addr, src, size);
}

// A register access is one access per register, as on every other protocol. In memory (tt-metal's launch and go
// messages) the payload stays one store instead, so a kernel waiting on it is woken once, with all of it in place.
void SWEmuleProtocol::read_ctrl(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    const size_t access_size = register_access_size(width);
    UMD_ASSERT(
        addr % access_size == 0 && size % access_size == 0,
        error::RuntimeError,
        "Register address and size must be aligned to the access width.");
    if (addr < memory_.l1_size()) {
        memory_.read(core, noc_id, addr, dst, size);
        return;
    }
    for (size_t offset = 0; offset < size; offset += access_size) {
        memory_.read(core, noc_id, addr + offset, static_cast<uint8_t*>(dst) + offset, access_size);
    }
}

void SWEmuleProtocol::write_ctrl(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    const size_t access_size = register_access_size(width);
    UMD_ASSERT(
        addr % access_size == 0 && size % access_size == 0,
        error::RuntimeError,
        "Register address and size must be aligned to the access width.");
    if (addr < memory_.l1_size()) {
        memory_.write(core, noc_id, addr, src, size);
        return;
    }
    for (size_t offset = 0; offset < size; offset += access_size) {
        memory_.write(core, noc_id, addr + offset, static_cast<const uint8_t*>(src) + offset, access_size);
    }
}

}  // namespace tt::umd
