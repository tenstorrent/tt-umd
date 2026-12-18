// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "pcie/tt_sim_tlb_window.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "pcie/simulation_tlb_allocator.hpp"
#include "pcie/tlb_window_common.hpp"
#include "register_access.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/tlb.hpp"

namespace tt::umd {

namespace {

const tlb_offsets* get_tlb_offsets(tt::ARCH arch, size_t tlb_size) {
    constexpr size_t SIZE_1MB = 1024 * 1024;
    constexpr size_t SIZE_2MB = 2 * 1024 * 1024;
    constexpr size_t SIZE_16MB = 16 * 1024 * 1024;
    constexpr size_t SIZE_4GB = 4ULL * 1024ULL * 1024ULL * 1024ULL;

    if (arch == tt::ARCH::WORMHOLE_B0) {
        if (tlb_size == SIZE_1MB) {
            return &wormhole::TLB_1M_OFFSET;
        }
        if (tlb_size == SIZE_2MB) {
            return &wormhole::TLB_2M_OFFSET;
        }
        if (tlb_size == SIZE_16MB) {
            return &wormhole::TLB_16M_OFFSET;
        }
        log_warning(LogUMD, "Unknown Wormhole TLB size: {} bytes, defaulting to 1MB offsets", tlb_size);
        return &wormhole::TLB_1M_OFFSET;
    }
    if (arch == tt::ARCH::BLACKHOLE) {
        if (tlb_size == SIZE_2MB) {
            return &blackhole::TLB_2M_OFFSET;
        }
        if (tlb_size == SIZE_4GB) {
            return &blackhole::TLB_4G_OFFSET;
        }
        log_warning(LogUMD, "Unknown Blackhole TLB size: {} bytes, defaulting to 2MB offsets", tlb_size);
        return &blackhole::TLB_2M_OFFSET;
    }
    log_warning(LogUMD, "Unsupported architecture for TLB configuration: {}", static_cast<int>(arch));
    // Default to Wormhole 1MB for unknown architectures.
    return &wormhole::TLB_1M_OFFSET;
}

}  // namespace

TTSimTlbWindow::TTSimTlbWindow(
    std::shared_ptr<SimulationTlbAllocator> allocator,
    TTSimCommunicator* communicator,
    int tlb_id,
    size_t size,
    TlbMapping mapping) :
    allocator_(std::move(allocator)),
    sim_communicator_(communicator),
    arch_(allocator_->get_architecture()),
    tlb_id_(tlb_id),
    tlb_size_(size),
    tlb_mapping_(mapping) {
    // QUASAR bypasses the simulation TLB allocator entirely (the communicator handles all I/O), so the allocator
    // has no pools and the get_*_from_index calls would throw.
    if (arch_ != tt::ARCH::QUASAR) {
        tlb_base_ = allocator_->get_tlb_address_from_index(tlb_id_);
        tlb_reg_addr_ = allocator_->get_tlb_reg_address_from_index(tlb_id_);
    }

    log_debug(LogUMD, "Created TTSimTlbWindow with ID {} size {} address 0x{:x}", tlb_id_, tlb_size_, tlb_base_);

    // The destructor does not run for a constructor that throws, so the index would leak.
    try {
        apply_tlb_config(tlb_data{});
    } catch (...) {
        release_tlb();
        throw;
    }
}

TTSimTlbWindow::~TTSimTlbWindow() noexcept { release_tlb(); }

void TTSimTlbWindow::release_tlb() noexcept {
    if (allocator_) {
        allocator_->deallocate_tlb_index(tlb_id_);
        allocator_ = nullptr;

        log_debug(LogUMD, "Freed simulation TLB with ID {}", tlb_id_);
    }
}

void TTSimTlbWindow::apply_tlb_config(const tlb_data& config) {
    const AlignedTlbConfig aligned = align_tlb_config(tlb_size_, config);
    tlb_config_ = aligned.config;
    offset_from_aligned_addr_ = aligned.offset_from_aligned_addr;
    // Quasar has no real TLB registers to program; the communicator handles all I/O directly.
    if (arch_ != tt::ARCH::QUASAR) {
        write_tlb_register();
    }
}

void TTSimTlbWindow::write_tlb_register() const {
    // The register holds the mapped address in units of the TLB size. Ordering and static VC are not supported
    // by TTSim, so they are programmed as 0.
    tlb_data reg_config = tlb_config_;
    reg_config.local_offset = tlb_config_.local_offset / tlb_size_;
    reg_config.ordering = 0;
    reg_config.static_vc = 0;
    reg_config.static_vc_buddy = 0;
    reg_config.static_vc_class = 0;

    log_debug(
        LogUMD,
        "Configured simulation TLB {} ({}) address 0x{:x} reg_addr 0x{:x} ({} bytes) with local_offset: {}, x_end: {}, "
        "y_end: {}, ordering: {}",
        tlb_id_,
        arch_ == tt::ARCH::WORMHOLE_B0 ? "Wormhole" : "Blackhole",
        tlb_base_,
        tlb_reg_addr_,
        arch_ == tt::ARCH::BLACKHOLE ? 12 : 8,
        reg_config.local_offset,
        reg_config.x_end,
        reg_config.y_end,
        reg_config.ordering);

    auto [reg_val, reg_val_high] = reg_config.apply_offset(*get_tlb_offsets(arch_, tlb_size_));

    if (arch_ == tt::ARCH::BLACKHOLE) {
        // Blackhole uses 12 bytes (96 bits) - 8 bytes low + 4 bytes from high.
        uint8_t reg_data[12];

        // First 8 bytes: low part.
        std::memcpy(reg_data, &reg_val, 8);

        // Next 4 bytes: lowest 4 bytes of high part.
        uint32_t reg_val_high_low = static_cast<uint32_t>(reg_val_high & 0xFFFFFFFF);
        std::memcpy(reg_data + 8, &reg_val_high_low, 4);

        sim_communicator_->pci_mem_write_bytes(tlb_reg_addr_, reg_data, 4);
        sim_communicator_->pci_mem_write_bytes(tlb_reg_addr_ + 4, reg_data + 4, 4);
        sim_communicator_->pci_mem_write_bytes(tlb_reg_addr_ + 8, reg_data + 8, 4);
    } else {
        // Wormhole uses 8 bytes (64 bits).
        sim_communicator_->pci_mem_write_bytes(tlb_reg_addr_, &reg_val, 8);
    }
}

void TTSimTlbWindow::write16(uint64_t offset, uint16_t value) { write_block(offset, &value, sizeof(value)); }

uint16_t TTSimTlbWindow::read16(uint64_t offset) {
    uint16_t value = 0;
    read_block(offset, &value, sizeof(value));
    return value;
}

void TTSimTlbWindow::write32(uint64_t offset, uint32_t value) { write_block(offset, &value, sizeof(value)); }

uint32_t TTSimTlbWindow::read32(uint64_t offset) {
    uint32_t value = 0;
    read_block(offset, &value, sizeof(value));
    return value;
}

void TTSimTlbWindow::write64(uint64_t offset, uint64_t value) { write_block(offset, &value, sizeof(value)); }

uint64_t TTSimTlbWindow::read64(uint64_t offset) {
    uint64_t value = 0;
    read_block(offset, &value, sizeof(value));
    return value;
}

void TTSimTlbWindow::write_aligned(uint64_t offset, const void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "write_aligned");
    write_registers_individually(*this, offset, data, size);
}

void TTSimTlbWindow::read_aligned(uint64_t offset, void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "read_aligned");
    read_registers_individually(*this, offset, data, size);
}

void TTSimTlbWindow::write_block(uint64_t offset, const void* data, size_t size) {
    validate_tlb_window_range(offset, size, get_size());
    // Quasar's TLB programs no TLB registers and is left without a base address, so a
    // physical address derived from it carries no identity for the core this window was created
    // for. Name the core explicitly. Wormhole and Blackhole keep the physical-address path.
    //
    // This is an arch check rather than a capability check because the simulator does not model
    // Quasar TLBs at all. If it ever does, this needs to become a capability check.
    if (arch_ != tt::ARCH::QUASAR) {
        sim_communicator_->pci_mem_write_bytes(get_physical_address(offset), data, static_cast<uint32_t>(size));
        return;
    }
    sim_communicator_->tile_write_bytes(
        static_cast<uint32_t>(tlb_config_.x_end),
        static_cast<uint32_t>(tlb_config_.y_end),
        get_device_address(offset),
        data,
        static_cast<uint32_t>(size));
}

void TTSimTlbWindow::read_block(uint64_t offset, void* data, size_t size) {
    validate_tlb_window_range(offset, size, get_size());
    if (arch_ != tt::ARCH::QUASAR) {
        sim_communicator_->pci_mem_read_bytes(get_physical_address(offset), data, static_cast<uint32_t>(size));
        return;
    }
    sim_communicator_->tile_read_bytes(
        static_cast<uint32_t>(tlb_config_.x_end),
        static_cast<uint32_t>(tlb_config_.y_end),
        get_device_address(offset),
        data,
        static_cast<uint32_t>(size));
}

void TTSimTlbWindow::configure(const TargetIoWindowConfig& config) {
    configure(config, default_tlb_ordering(/*carries_ordering=*/true));
}

void TTSimTlbWindow::configure(const TargetIoWindowConfig& config, IoOrdering ordering) {
    apply_tlb_config(make_tlb_config(arch_, config, ordering, WindowFlags::None, /*carries_ordering=*/true));
    ordering_ = ordering;
}

// configure() accepts no non-direction flag, so there are none to report.
TargetIoWindowConfig TTSimTlbWindow::get_target_config() const {
    return make_target_config(tlb_config_, get_device_address(0), WindowFlags::None);
}

IoOrdering TTSimTlbWindow::get_io_ordering() const { return ordering_; }

size_t TTSimTlbWindow::get_size() const { return tlb_size_ - offset_from_aligned_addr_; }

HostMemoryCaching TTSimTlbWindow::get_memory_caching_type() const { return get_tlb_memory_caching(tlb_mapping_); }

uint64_t TTSimTlbWindow::get_physical_address(uint64_t offset) const {
    // This should give us the physical address in the simulated device memory space.
    return tlb_base_ + offset_from_aligned_addr_ + offset;
}

uint64_t TTSimTlbWindow::get_device_address(uint64_t window_offset) const {
    return tlb_config_.local_offset + offset_from_aligned_addr_ + window_offset;
}

}  // namespace tt::umd
