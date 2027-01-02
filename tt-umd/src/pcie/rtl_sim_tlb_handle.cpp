// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "pcie/rtl_sim_tlb_handle.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <tt-logger/tt-logger.hpp>

#include "pcie/simulation_tlb_allocator.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

RtlSimTlbHandle::RtlSimTlbHandle(
    std::shared_ptr<SimulationTlbAllocator> allocator, int tlb_id, size_t size, TlbMapping mapping) :
    allocator_(std::move(allocator)) {
    UMD_ASSERT(size > 0, error::RuntimeError, "Simulation TLB window size must be non-zero.");
    tlb_id_ = tlb_id;
    tlb_size_ = size;
    tlb_mapping_ = mapping;

    // QUASAR bypasses the simulation TLB allocator (see SimulationProtocol::allocate_tlb_window);
    // skip the allocator query for it so get_tlb_address_from_index doesn't throw on the empty pool.
    if (allocator_ && allocator_->get_architecture() != tt::ARCH::QUASAR) {
        // This is a fake, non-dereferenceable pointer used only for address arithmetic.
        // For RTL sim, bar0_base is 0, so this will be a near-null address.
        tlb_base_ = reinterpret_cast<uint8_t*>(allocator_->get_tlb_address_from_index(tlb_id_));
    }

    log_debug(
        LogUMD,
        "Created RtlSimTlbHandle with ID {} size {} address 0x{:x}",
        tlb_id_,
        tlb_size_,
        reinterpret_cast<uint64_t>(tlb_base_));
}

std::unique_ptr<RtlSimTlbHandle> RtlSimTlbHandle::create(
    std::shared_ptr<SimulationTlbAllocator> allocator, int tlb_id, size_t size, TlbMapping mapping) {
    return std::unique_ptr<RtlSimTlbHandle>(new RtlSimTlbHandle(std::move(allocator), tlb_id, size, mapping));
}

RtlSimTlbHandle::~RtlSimTlbHandle() noexcept { RtlSimTlbHandle::free_tlb(); }

void RtlSimTlbHandle::configure(const tlb_data& new_config) {
    tlb_config_ = new_config;
    tlb_config_.local_offset = new_config.local_offset / tlb_size_;

    // These fields are not used for RTL sim.
    tlb_config_.ordering = 0;
    tlb_config_.static_vc = 0;
    tlb_config_.static_vc_buddy = 0;
    tlb_config_.static_vc_class = 0;

    log_debug(
        LogUMD,
        "Configured RTL sim TLB {} with local_offset: {}, x_end: {}, y_end: {}",
        tlb_id_,
        tlb_config_.local_offset,
        tlb_config_.x_end,
        tlb_config_.y_end);
}

void RtlSimTlbHandle::free_tlb() noexcept {
    if (allocator_) {
        allocator_->deallocate_tlb_index(tlb_id_);
        allocator_ = nullptr;

        log_debug(LogUMD, "Freed RTL sim TLB with ID {}", tlb_id_);
    }
}

tt::ARCH RtlSimTlbHandle::get_arch() const { return allocator_->get_architecture(); }

}  // namespace tt::umd
