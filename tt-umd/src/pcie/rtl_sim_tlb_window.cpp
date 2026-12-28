// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "pcie/rtl_sim_tlb_window.hpp"

#include <functional>
#include <utility>

#include "pcie/rtl_sim_tlb_handle.hpp"
#include "pcie/tlb_window_common.hpp"
#include "register_access.hpp"
#include "simulation/rtl_sim_wire_core.hpp"
#include "simulation/word_access.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/simulation/rtl_sim_communicator.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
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
    std::unique_ptr<TlbHandle> handle,
    RtlSimCommunicator* communicator,
    const att::EndpointResolver* resolver,
    const SocDescriptor* soc_descriptor) :
    tlb_handle_(std::move(handle)), communicator_(communicator), resolver_(resolver), soc_descriptor_(soc_descriptor) {
    offset_from_aligned_addr_ = configure_tlb_aligned(*tlb_handle_, tlb_data{});
}

void RtlSimTlbWindow::translate_and_write(uint64_t offset, const void* data, size_t size) {
    validate_tlb_window_range(offset, size, get_size());
    const auto& config = tlb_handle_->get_config();
    const tt_xy_pair core(config.x_end, config.y_end);
    const uint64_t device_addr = simulated_tlb_device_address(*tlb_handle_, offset_from_aligned_addr_ + offset);
    const uint64_t user_bits = user_bits_from_window_flags(window_flags_);
    if (resolver_ == nullptr) {
        const tt_xy_pair wire_core = rtl_sim_wire_core(soc_descriptor_, core, static_cast<NocId>(config.noc_sel));
        communicator_->tile_write_bytes(
            static_cast<uint32_t>(wire_core.x),
            static_cast<uint32_t>(wire_core.y),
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
    const auto& config = tlb_handle_->get_config();
    const tt_xy_pair core(config.x_end, config.y_end);
    const uint64_t device_addr = simulated_tlb_device_address(*tlb_handle_, offset_from_aligned_addr_ + offset);
    const uint64_t user_bits = user_bits_from_window_flags(window_flags_);
    if (resolver_ == nullptr) {
        const tt_xy_pair wire_core = rtl_sim_wire_core(soc_descriptor_, core, static_cast<NocId>(config.noc_sel));
        communicator_->tile_read_bytes(
            static_cast<uint32_t>(wire_core.x),
            static_cast<uint32_t>(wire_core.y),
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
    const tlb_data tlb_config =
        make_tlb_config(tlb_handle_->get_arch(), config, ordering, supported_window_flags(), /*carries_ordering=*/true);
    window_flags_ = config.flags & ~WindowFlags::DirectionMask;
    offset_from_aligned_addr_ = configure_tlb_aligned(*tlb_handle_, tlb_config);
    ordering_ = ordering;
}

TargetIoWindowConfig RtlSimTlbWindow::get_target_config() const {
    return make_target_config(
        tlb_handle_->get_config(),
        simulated_tlb_device_address(*tlb_handle_, offset_from_aligned_addr_),
        window_flags_);
}

IoOrdering RtlSimTlbWindow::get_io_ordering() const { return ordering_; }

size_t RtlSimTlbWindow::get_size() const { return tlb_handle_->get_size() - offset_from_aligned_addr_; }

HostMemoryCaching RtlSimTlbWindow::get_memory_caching_type() const {
    return get_tlb_memory_caching(tlb_handle_->get_tlb_mapping());
}

}  // namespace tt::umd
