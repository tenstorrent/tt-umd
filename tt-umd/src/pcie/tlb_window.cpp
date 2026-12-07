// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/pcie/tlb_window.hpp"

#include <memory>
#include <utility>

#include "pcie/tlb_window_common.hpp"
#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"

namespace tt::umd {

TlbWindow::TlbWindow(std::unique_ptr<TlbHandle> handle, const tlb_data config, IoSafety io_safety) :
    tlb_handle(std::move(handle)), io_safety_(io_safety) {
    offset_from_aligned_addr = configure_tlb_aligned(*tlb_handle, config);
}

TlbHandle& TlbWindow::handle_ref() const { return *tlb_handle; }

size_t TlbWindow::get_size() const { return tlb_handle->get_size() - offset_from_aligned_addr; }

void TlbWindow::validate(uint64_t offset, size_t size) const { validate_tlb_window_range(offset, size, get_size()); }

void TlbWindow::configure(const tlb_data& new_config) {
    offset_from_aligned_addr = configure_tlb_aligned(*tlb_handle, new_config);
}

void TlbWindow::write_aligned(uint64_t offset, const void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "write_aligned");
    write_register(offset, data, size);
}

void TlbWindow::read_aligned(uint64_t offset, void* data, size_t size) {
    validate_tlb_window_aligned(offset, size, "read_aligned");
    read_register(offset, data, size);
}

void TlbWindow::configure(const TargetIoWindowConfig& config) {
    configure(config, default_tlb_ordering(carries_ordering()));
}

void TlbWindow::configure(const TargetIoWindowConfig& config, IoOrdering ordering) {
    const tlb_data tlb_config =
        make_tlb_config(handle_ref().get_arch(), config, ordering, supported_window_flags(), carries_ordering());
    // A TLB mapping has no field for the non-direction flags, so they are kept as window state.
    window_flags_ = config.flags & ~WindowFlags::DirectionMask;
    configure(tlb_config);
}

TargetIoWindowConfig TlbWindow::get_target_config() const {
    return make_target_config(handle_ref().get_config(), get_base_address(), window_flags_);
}

IoOrdering TlbWindow::get_io_ordering() const { return get_tlb_ordering(handle_ref().get_config()); }

HostMemoryCaching TlbWindow::get_memory_caching_type() const {
    return get_tlb_memory_caching(handle_ref().get_tlb_mapping());
}

uint64_t TlbWindow::get_total_offset(uint64_t offset) const { return offset + offset_from_aligned_addr; }

uint64_t TlbWindow::get_base_address() const {
    return handle_ref().get_config().local_offset + offset_from_aligned_addr;
}

}  // namespace tt::umd
