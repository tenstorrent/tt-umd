// SPDX-FileCopyrightText: (c) 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <stdexcept>

#include "pcie/rtl_sim_tlb_window.hpp"
#include "pcie/simulation_tlb_allocator.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_qsr1_att_map.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt;
using namespace tt::umd;

namespace rtl_sim_tlb_window_test {

// Arbitrary nonzero base; nothing here dereferences a TLB, so the value only feeds address math.
constexpr uint64_t TEST_BAR0_BASE = 0x10000000ULL;

// The Quasar simulation has no TLBs, so it uses a 4GB dummy window; size per arch like the product
// code so the Quasar case stays on its real path.
size_t window_size_for(tt::ARCH arch) { return arch == tt::ARCH::QUASAR ? (4ULL * 1024 * 1024 * 1024) : (1 << 21); }

TargetIoWindowConfig make_target() {
    TargetIoWindowConfig target;
    target.core_start = tt_xy_pair(1, 1);
    target.addr = 0x1000;
    target.noc = NocId::NOC0;
    return target;
}

// RtlSimTlbWindow keeps its config in software and only touches the communicator on an actual
// read/write, so a window can be built for configure()-only tests with no card, no simulator
// process, and a null communicator.
//
// Parameterized over arch because the allocator hands Quasar a bypass index and keeps no pools for
// it. Blackhole is the ordinary-TLB counterpart.
class RtlSimTlbWindowFlags : public ::testing::TestWithParam<tt::ARCH> {
protected:
    // A non-null resolver makes the window address the device by flat address instead of coordinates.
    std::unique_ptr<IoWindow> make_window(const att::EndpointResolver* resolver = nullptr) {
        const size_t size = window_size_for(GetParam());
        allocator_ = std::make_shared<SimulationTlbAllocator>(TEST_BAR0_BASE, GetParam());
        const int tlb_id = allocator_->allocate_tlb_index(size);
        EXPECT_NE(tlb_id, -1);
        return std::make_unique<RtlSimTlbWindow>(
            allocator_,
            tlb_id,
            size,
            TlbMapping::WC,
            /*communicator=*/nullptr,
            resolver,
            /*soc_descriptor=*/nullptr);
    }

private:
    std::shared_ptr<SimulationTlbAllocator> allocator_;
};

// The RTL sim carries AXI awuser/aruser on the wire, so it is the one TLB-backed IoWindow that can
// honor WindowFlags::Snoop. Accepting it and reporting it back is what lets a caller ask for a
// snooped transaction at all.
TEST_P(RtlSimTlbWindowFlags, ConfigureAcceptsAndReportsSnoopFlag) {
    auto window = make_window();

    TargetIoWindowConfig target = make_target();
    EXPECT_EQ(window->get_target_config().flags, WindowFlags::None)
        << "A default-created window should request no flags";

    target.flags = WindowFlags::Snoop;
    window->configure(target);
    EXPECT_EQ(window->get_target_config().flags, WindowFlags::Snoop);

    // Flags are window state, not part of the mapping, so reconfiguring to a different target
    // without flags must clear them rather than leave the previous request in force.
    target.flags = WindowFlags::None;
    window->configure(target);
    EXPECT_EQ(window->get_target_config().flags, WindowFlags::None);
}

// Snoop is expressible on this path; Atomic is not. Rejecting the unsupported one keeps the
// "fail loudly rather than silently drop" contract that applies to every other TLB-backed window.
TEST_P(RtlSimTlbWindowFlags, ConfigureRejectsUnsupportedFlags) {
    auto window = make_window();

    TargetIoWindowConfig target = make_target();
    target.flags = WindowFlags::Atomic;
    EXPECT_ANY_THROW(window->configure(target));

    target.flags = WindowFlags::Snoop | WindowFlags::Atomic;
    EXPECT_ANY_THROW(window->configure(target)) << "A supported flag must not smuggle an unsupported one through";
}

// The simulator does not carry user bits on the global accesses a flat-address device makes, so
// snoop must be refused there rather than dropped on the way out.
TEST_P(RtlSimTlbWindowFlags, FlatAddressWindowRejectsSnoop) {
    const att::EndpointResolver resolver(att::GRENDEL_QSR1_MAP);
    auto window = make_window(&resolver);

    TargetIoWindowConfig target = make_target();
    target.flags = WindowFlags::Snoop;
    EXPECT_ANY_THROW(window->configure(target));
}

// The window must report the byte address it was configured with, not one scaled to window-size units. Past 4 GiB the
// address lies beyond the first window on every arch.
TEST_P(RtlSimTlbWindowFlags, TargetConfigReportsTheConfiguredAddress) {
    auto window = make_window();

    TargetIoWindowConfig target = make_target();
    target.addr = 0x100200100;
    window->configure(target);

    EXPECT_EQ(window->get_target_config().addr, 0x100200100u);
}

// A simulated window has no hardware ordering, so it must still report the one it was configured with.
TEST_P(RtlSimTlbWindowFlags, ConfigureReportsTheRequestedOrdering) {
    auto window = make_window();

    window->configure(make_target(), IoOrdering::POSTED);

    EXPECT_EQ(window->get_io_ordering(), IoOrdering::POSTED);
}

// An offset near the top of the address space must not wrap past the bounds check into a device access.
TEST_P(RtlSimTlbWindowFlags, BlockAccessNearAddressSpaceEndThrows) {
    auto window = make_window();
    uint8_t data[8] = {};

    EXPECT_THROW(window->read_block(UINT64_MAX - 3, data, sizeof(data)), std::out_of_range);
}

TEST_P(RtlSimTlbWindowFlags, AlignedAccessNearAddressSpaceEndThrows) {
    auto window = make_window();
    uint8_t data[8] = {};

    EXPECT_THROW(window->write_aligned(UINT64_MAX - 3, data, sizeof(data)), std::out_of_range);
}

// A window gives its TLB index back to the allocator when it goes away, so the index can be reused.
// Blackhole only: the Quasar allocator hands out dummy ids and tracks nothing.
TEST(RtlSimTlbWindow, DestructionReleasesTlbIndex) {
    auto allocator = std::make_shared<SimulationTlbAllocator>(TEST_BAR0_BASE, tt::ARCH::BLACKHOLE);
    constexpr size_t size_2mb = 1 << 21;
    const int tlb_id = allocator->allocate_tlb_index(size_2mb);
    ASSERT_NE(tlb_id, -1);

    {
        RtlSimTlbWindow window(
            allocator,
            tlb_id,
            size_2mb,
            TlbMapping::WC,
            /*communicator=*/nullptr,
            /*resolver=*/nullptr,
            /*soc_descriptor=*/nullptr);
    }

    EXPECT_EQ(allocator->allocate_tlb_index(size_2mb), tlb_id);
}

INSTANTIATE_TEST_SUITE_P(
    Arch,
    RtlSimTlbWindowFlags,
    ::testing::Values(tt::ARCH::BLACKHOLE, tt::ARCH::QUASAR),
    [](const ::testing::TestParamInfo<tt::ARCH>& info) { return std::string(tt::arch_to_str(info.param)); });

}  // namespace rtl_sim_tlb_window_test
