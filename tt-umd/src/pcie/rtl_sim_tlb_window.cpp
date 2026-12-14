// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "pcie/rtl_sim_tlb_window.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "pcie/simulation_tlb_allocator.hpp"
#include "pcie/tlb_window_common.hpp"
#include "register_access.hpp"
#include "simulation/word_access.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/simulation/rtl_sim_communicator.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"

namespace tt::umd {

namespace {

// Bit positions in the AXI awuser/aruser word, per the NPU-in AXI master layout.
constexpr int kAxiUserBitSnoop = 8;  // cce_cmd_snoop

uint64_t user_bits_from_window_flags(WindowFlags flags) {
    uint64_t bits = 0;
    if ((flags & WindowFlags::Snoop) != WindowFlags::None) {
        bits |= (1ULL << kAxiUserBitSnoop);
    }
    return bits;
}

}  // namespace

RtlSimTlbWindow::RtlSimTlbWindow(
    std::shared_ptr<SimulationTlbAllocator> allocator,
    int tlb_id,
    size_t size,
    TlbMapping mapping,
    RtlSimCommunicator* communicator,
    const att::EndpointResolver* resolver,
    const SocDescriptor* soc_descriptor) :
    allocator_(std::move(allocator)),
    tlb_id_(tlb_id),
    tlb_size_(size),
    tlb_mapping_(mapping),
    communicator_(communicator),
    resolver_(resolver),
    soc_descriptor_(soc_descriptor) {
    const AlignedTlbConfig aligned = align_tlb_config(tlb_size_, tlb_data{});
    tlb_config_ = aligned.config;
    offset_from_aligned_addr_ = aligned.offset_from_aligned_addr;

    log_debug(LogUMD, "Created RtlSimTlbWindow with ID {} size {}", tlb_id_, tlb_size_);
}

RtlSimTlbWindow::~RtlSimTlbWindow() noexcept {
    allocator_->deallocate_tlb_index(tlb_id_);

    log_debug(LogUMD, "Freed RTL sim TLB with ID {}", tlb_id_);
}

void RtlSimTlbWindow::translate_and_write(uint64_t offset, const void* data, size_t size) {
    validate_tlb_window_range(offset, size, get_size());
    const tt_xy_pair core(tlb_config_.x_end, tlb_config_.y_end);
    const uint64_t device_addr = get_device_address(offset);
    const uint64_t user_bits = user_bits_from_window_flags(window_flags_);
    if (resolver_ == nullptr) {
        communicator_->tile_write_bytes(
            static_cast<uint32_t>(core.x),
            static_cast<uint32_t>(core.y),
            device_addr,
            data,
            static_cast<uint32_t>(size),
            user_bits);
        return;
    }
    // In flat-address mode the address alone names the destination, and the simulator moves whole
    // words, so a partial first or last word is read, merged and written back (see word_access.hpp).
    const uint64_t flat_addr = att::resolve_translated(*resolver_, *soc_descriptor_, core, device_addr, size);
    write_bytes_as_words(
        flat_addr,
        data,
        static_cast<uint32_t>(size),
        [this](uint64_t a, void* d, uint32_t n) { communicator_->global_read_words(a, d, n); },
        [this](uint64_t a, const void* d, uint32_t n) { communicator_->global_write_words(a, d, n); });
}

void RtlSimTlbWindow::translate_and_read(uint64_t offset, void* data, size_t size) {
    validate_tlb_window_range(offset, size, get_size());
    const tt_xy_pair core(tlb_config_.x_end, tlb_config_.y_end);
    const uint64_t device_addr = get_device_address(offset);
    const uint64_t user_bits = user_bits_from_window_flags(window_flags_);
    if (resolver_ == nullptr) {
        communicator_->tile_read_bytes(
            static_cast<uint32_t>(core.x),
            static_cast<uint32_t>(core.y),
            device_addr,
            data,
            static_cast<uint32_t>(size),
            user_bits);
        return;
    }
    const uint64_t flat_addr = att::resolve_translated(*resolver_, *soc_descriptor_, core, device_addr, size);
    read_bytes_as_words(flat_addr, data, static_cast<uint32_t>(size), [this](uint64_t a, void* d, uint32_t n) {
        communicator_->global_read_words(a, d, n);
    });
}

void RtlSimTlbWindow::write16(uint64_t offset, uint16_t value) { translate_and_write(offset, &value, sizeof(value)); }

uint16_t RtlSimTlbWindow::read16(uint64_t offset) {
    uint16_t value = 0;
    translate_and_read(offset, &value, sizeof(value));
    return value;
}

void RtlSimTlbWindow::write32(uint64_t offset, uint32_t value) { translate_and_write(offset, &value, sizeof(value)); }

uint32_t RtlSimTlbWindow::read32(uint64_t offset) {
    uint32_t value = 0;
    translate_and_read(offset, &value, sizeof(value));
    return value;
}

void RtlSimTlbWindow::write64(uint64_t offset, uint64_t value) { translate_and_write(offset, &value, sizeof(value)); }

uint64_t RtlSimTlbWindow::read64(uint64_t offset) {
    uint64_t value = 0;
    translate_and_read(offset, &value, sizeof(value));
    return value;
}

void RtlSimTlbWindow::write_aligned(uint64_t offset, const void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "write_aligned");
    write_registers_individually(*this, offset, data, size);
}

void RtlSimTlbWindow::read_aligned(uint64_t offset, void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "read_aligned");
    read_registers_individually(*this, offset, data, size);
}

void RtlSimTlbWindow::write_block(uint64_t offset, const void* data, size_t size) {
    translate_and_write(offset, data, size);
}

void RtlSimTlbWindow::read_block(uint64_t offset, void* data, size_t size) { translate_and_read(offset, data, size); }

void RtlSimTlbWindow::configure(const TargetIoWindowConfig& config) {
    configure(config, default_tlb_ordering(/*carries_ordering=*/true));
}

void RtlSimTlbWindow::configure(const TargetIoWindowConfig& config, IoOrdering ordering) {
    const tlb_data tlb_config = make_tlb_config(
        allocator_->get_architecture(), config, ordering, supported_window_flags(), /*carries_ordering=*/true);
    window_flags_ = config.flags & ~WindowFlags::DirectionMask;
    const AlignedTlbConfig aligned = align_tlb_config(tlb_size_, tlb_config);
    tlb_config_ = aligned.config;
    offset_from_aligned_addr_ = aligned.offset_from_aligned_addr;
    ordering_ = ordering;

    log_debug(
        LogUMD,
        "Configured RTL sim TLB {} with local_offset: {}, x_end: {}, y_end: {}",
        tlb_id_,
        tlb_config_.local_offset,
        tlb_config_.x_end,
        tlb_config_.y_end);
}

TargetIoWindowConfig RtlSimTlbWindow::get_target_config() const {
    return make_target_config(tlb_config_, get_device_address(0), window_flags_);
}

IoOrdering RtlSimTlbWindow::get_io_ordering() const { return ordering_; }

size_t RtlSimTlbWindow::get_size() const { return tlb_size_ - offset_from_aligned_addr_; }

HostMemoryCaching RtlSimTlbWindow::get_memory_caching_type() const { return get_tlb_memory_caching(tlb_mapping_); }

uint64_t RtlSimTlbWindow::get_device_address(uint64_t window_offset) const {
    return tlb_config_.local_offset + offset_from_aligned_addr_ + window_offset;
}

}  // namespace tt::umd
