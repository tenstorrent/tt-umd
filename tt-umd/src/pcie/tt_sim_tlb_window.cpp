// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "pcie/tt_sim_tlb_window.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#include "pcie/tlb_window_common.hpp"
#include "pcie/tt_sim_tlb_handle.hpp"
#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/tlb.hpp"

namespace tt::umd {

TTSimTlbWindow::TTSimTlbWindow(std::unique_ptr<TlbHandle> handle, TTSimCommunicator* communicator) :
    tlb_handle_(std::move(handle)), sim_communicator_(communicator) {
    configure_tlb_aligned(*tlb_handle_, config_);
}

// The simulator decodes a BAR access through the TLB entry like the hardware does, so an access running past the
// mapping is split and the entry moved for the rest, as on silicon.
template <typename Access>
void TTSimTlbWindow::access_mapped(uint64_t offset, size_t size, size_t unit_size, const Access& access) {
    validate_tlb_window_range(offset, size, get_size());
    access_tlb_mapping(
        *tlb_handle_,
        config_,
        simulated_tlb_device_address(*tlb_handle_, 0),
        mapping_unknown_,
        offset,
        size,
        unit_size,
        access);
}

void TTSimTlbWindow::write_units(uint64_t offset, const void* data, size_t size, size_t unit_size) {
    access_mapped(offset, size, unit_size, [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        write_mapped(mapping_offset, static_cast<const uint8_t*>(data) + piece_start, piece_size);
    });
}

void TTSimTlbWindow::read_units(uint64_t offset, void* data, size_t size, size_t unit_size) {
    access_mapped(offset, size, unit_size, [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        read_mapped(mapping_offset, static_cast<uint8_t*>(data) + piece_start, piece_size);
    });
}

void TTSimTlbWindow::write16(uint64_t offset, uint16_t value) {
    write_units(offset, &value, sizeof(value), sizeof(value));
}

uint16_t TTSimTlbWindow::read16(uint64_t offset) {
    uint16_t value = 0;
    read_units(offset, &value, sizeof(value), sizeof(value));
    return value;
}

void TTSimTlbWindow::write32(uint64_t offset, uint32_t value) {
    write_units(offset, &value, sizeof(value), sizeof(value));
}

uint32_t TTSimTlbWindow::read32(uint64_t offset) {
    uint32_t value = 0;
    read_units(offset, &value, sizeof(value), sizeof(value));
    return value;
}

void TTSimTlbWindow::write64(uint64_t offset, uint64_t value) {
    write_units(offset, &value, sizeof(value), sizeof(value));
}

uint64_t TTSimTlbWindow::read64(uint64_t offset) {
    uint64_t value = 0;
    read_units(offset, &value, sizeof(value), sizeof(value));
    return value;
}

void TTSimTlbWindow::write_block(uint64_t offset, const void* data, size_t size) { write_units(offset, data, size, 1); }

void TTSimTlbWindow::read_block(uint64_t offset, void* data, size_t size) { read_units(offset, data, size, 1); }

// One register per simulator access, since a wider request reaches only a single register.
void TTSimTlbWindow::write_aligned(uint64_t offset, const void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "write_aligned");
    access_mapped(offset, size, sizeof(uint32_t), [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        for (size_t word = 0; word < piece_size; word += sizeof(uint32_t)) {
            write_mapped(
                mapping_offset + word, static_cast<const uint8_t*>(data) + piece_start + word, sizeof(uint32_t));
        }
    });
}

void TTSimTlbWindow::read_aligned(uint64_t offset, void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "read_aligned");
    access_mapped(offset, size, sizeof(uint32_t), [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        for (size_t word = 0; word < piece_size; word += sizeof(uint32_t)) {
            read_mapped(mapping_offset + word, static_cast<uint8_t*>(data) + piece_start + word, sizeof(uint32_t));
        }
    });
}

void TTSimTlbWindow::write_mapped(uint64_t mapping_offset, const void* data, size_t size) {
    // Quasar's TLB handle programs no TLB registers and is left without a base address, so a
    // physical address derived from it carries no identity for the core this window was created
    // for. Name the core explicitly. Wormhole and Blackhole keep the physical-address path.
    //
    // This is an arch check rather than a capability check because the simulator does not model
    // Quasar TLBs at all. If it ever does, this needs to become a capability check.
    if (tlb_handle_->get_arch() != tt::ARCH::QUASAR) {
        sim_communicator_->pci_mem_write_bytes(get_physical_address(mapping_offset), data, static_cast<uint32_t>(size));
        return;
    }
    const tlb_data& config = tlb_handle_->get_config();
    sim_communicator_->tile_write_bytes(
        static_cast<uint32_t>(config.x_end),
        static_cast<uint32_t>(config.y_end),
        simulated_tlb_device_address(*tlb_handle_, mapping_offset),
        data,
        static_cast<uint32_t>(size));
}

void TTSimTlbWindow::read_mapped(uint64_t mapping_offset, void* data, size_t size) {
    if (tlb_handle_->get_arch() != tt::ARCH::QUASAR) {
        sim_communicator_->pci_mem_read_bytes(get_physical_address(mapping_offset), data, static_cast<uint32_t>(size));
        return;
    }
    const tlb_data& config = tlb_handle_->get_config();
    sim_communicator_->tile_read_bytes(
        static_cast<uint32_t>(config.x_end),
        static_cast<uint32_t>(config.y_end),
        simulated_tlb_device_address(*tlb_handle_, mapping_offset),
        data,
        static_cast<uint32_t>(size));
}

void TTSimTlbWindow::configure(const TargetIoWindowConfig& config) {
    configure(config, default_tlb_ordering(/*carries_ordering=*/true));
}

void TTSimTlbWindow::configure(const TargetIoWindowConfig& config, IoOrdering ordering) {
    const tlb_data tlb_config =
        make_tlb_config(tlb_handle_->get_arch(), config, ordering, WindowFlags::None, /*carries_ordering=*/true);
    mapping_unknown_ = true;
    configure_tlb_aligned(*tlb_handle_, tlb_config);
    mapping_unknown_ = false;
    config_ = tlb_config;
    ordering_ = ordering;
}

// configure() accepts no non-direction flag, so there are none to report.
TargetIoWindowConfig TTSimTlbWindow::get_target_config() const {
    return make_target_config(config_, config_.local_offset, WindowFlags::None);
}

IoOrdering TTSimTlbWindow::get_io_ordering() const { return ordering_; }

size_t TTSimTlbWindow::get_size() const { return tlb_handle_->get_size(); }

HostMemoryCaching TTSimTlbWindow::get_memory_caching_type() const {
    return get_tlb_memory_caching(tlb_handle_->get_tlb_mapping());
}

uint64_t TTSimTlbWindow::get_physical_address(uint64_t mapping_offset) const {
    return reinterpret_cast<uint64_t>(tlb_handle_->get_base()) + mapping_offset;
}

}  // namespace tt::umd
