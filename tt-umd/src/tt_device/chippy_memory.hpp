// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// INTERNAL, chippy-aware header (C++20). Do not include from public UMD headers.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "address_translation.h"  // chippy
#include "transport_interface.h"  // chippy

#include "flat_address_transport.hpp"

namespace tt::umd {

class SocDescriptor;

/**
 * Chippy Memory windows for chiplet-local AXI. Mimir contributes config, GDDR, and CCE SRAM
 * when the descriptor has SMC cores. Keraunos contributes its SRAM and control windows when
 * the descriptor names that chiplet. A block that is absent adds no windows.
 *
 * Used by both emu_axi and JTAG2AXI so aligned SRAM/DRAM/config accesses take the same
 * bulk_read_bytes / bulk_write_bytes path. A write must start on a 4-byte boundary. A write whose size
 * is not a multiple of 4 keeps the other bytes of its last word on memory regions. Partial reads use
 * TransportInterface::read with a 4-byte minimum word size.
 */
class ChippyMemoryMap : public FlatAddressTransport {
public:
    using Transport = chippy::transport::TransportInterface;

    ChippyMemoryMap(
        const SocDescriptor& soc_descriptor,
        std::vector<std::shared_ptr<Transport>> chiplet_transports,
        std::string device_name);

    void read(uint64_t flat_address, void* dst, std::size_t size) const override;
    void write(uint64_t flat_address, const void* src, std::size_t size) override;

private:
    using ChippyMemory = chippy::address_translation::Memory<std::uint32_t>;

    struct MemoryRegion {
        uint64_t flat_base = 0;
        uint64_t local_base = 0;
        std::shared_ptr<Transport> transport;
        std::unique_ptr<ChippyMemory> memory;
        bool preserve_partial_words = false;

        bool contains(uint64_t address, std::size_t size) const;
        std::size_t offset(uint64_t address) const;
        uint64_t local_address(uint64_t address) const;
        void read(uint64_t address, void* dst, std::size_t size) const;
        void write(uint64_t address, const void* src, std::size_t size);
    };

    MemoryRegion make_region(
        uint64_t flat_base,
        uint64_t local_base,
        std::size_t size,
        const std::shared_ptr<Transport>& transport,
        bool preserve_partial_words);
    MemoryRegion* find_memory(uint64_t address, std::size_t size) const;
    // Each present block consumes the next transports. A missing block consumes none.
    void add_mimir_regions(
        const SocDescriptor& soc_descriptor,
        const std::vector<std::shared_ptr<Transport>>& chiplet_transports,
        std::size_t& transport_index);
    void add_keraunos_regions(
        const SocDescriptor& soc_descriptor,
        const std::vector<std::shared_ptr<Transport>>& chiplet_transports,
        std::size_t& transport_index);

    std::string device_name_;
    // Memory stores a reference to this flag; it must outlive every ChippyMemory.
    bool use_global_addressing_ = false;
    mutable std::vector<MemoryRegion> memory_regions_;
};

}  // namespace tt::umd
