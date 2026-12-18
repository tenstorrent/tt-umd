// SPDX-FileCopyrightText: (c) 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>

#include "pcie/simulation_tlb_allocator.hpp"
#include "pcie/tt_sim_tlb_handle.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt;
using namespace tt::umd;

namespace tt_sim_tlb_handle_test {

// Arbitrary nonzero base; configure() on a bypassed handle never dereferences it.
constexpr uint64_t TEST_BAR0_BASE = 0x10000000ULL;

// The Quasar simulation without BAR2 has no TLB windows, so windows use a 4GB dummy size.
constexpr size_t QUASAR_WINDOW_SIZE = 4ULL * 1024 * 1024 * 1024;

// A Quasar allocator without BAR2 is bypassed: even when an inbound route would answer, the handle must
// leave every access to the simulator's tile API rather than map the window through the BAR.
TEST(TTSimTlbHandle, BypassedQuasarAllocatorIsNeverMappedThroughBar) {
    auto allocator = std::make_shared<SimulationTlbAllocator>(TEST_BAR0_BASE, tt::ARCH::QUASAR);
    ASSERT_TRUE(allocator->is_bypassed());
    const int tlb_id = allocator->allocate_tlb_index(QUASAR_WINDOW_SIZE);
    ASSERT_NE(tlb_id, -1);

    auto route_always_answers = [](tt_xy_pair, uint64_t) -> std::optional<uint64_t> { return 0x100'0000'0000ULL; };
    auto handle = TTSimTlbHandle::create(
        allocator, /*communicator=*/nullptr, tlb_id, QUASAR_WINDOW_SIZE, TlbMapping::WC, route_always_answers);

    tlb_data config;
    config.x_end = 1;
    config.y_end = 1;
    config.local_offset = 0;
    handle->configure(config);

    EXPECT_FALSE(handle->is_mapped_through_bar());
}

}  // namespace tt_sim_tlb_handle_test
