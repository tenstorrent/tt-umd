// SPDX-FileCopyrightText: (c) 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <stdexcept>

#include "pcie/rtl_sim_tlb_handle.hpp"
#include "pcie/rtl_sim_tlb_window.hpp"
#include "pcie/simulation_tlb_allocator.hpp"
#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_qsr1_att_map.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"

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

// RtlSimTlbHandle keeps its config in software and RtlSimTlbWindow only touches the communicator on
// an actual read/write, so a window can be built for configure()-only tests with no card, no
// simulator process, and a null communicator.
//
// Parameterized over arch because Quasar takes different branches on the way here: the allocator
// keeps no pools for it and RtlSimTlbHandle skips the base-address query. Blackhole is the
// ordinary-TLB counterpart.
class RtlSimTlbWindowFlags : public ::testing::TestWithParam<tt::ARCH> {
protected:
    // A non-null resolver makes the window address the device by flat address instead of coordinates.
    std::unique_ptr<IoWindow> make_window(const att::EndpointResolver* resolver = nullptr) {
        const size_t size = window_size_for(GetParam());
        allocator_ = std::make_shared<SimulationTlbAllocator>(TEST_BAR0_BASE, GetParam());
        const int tlb_id = allocator_->allocate_tlb_index(size);
        EXPECT_NE(tlb_id, -1);
        return std::make_unique<RtlSimTlbWindow>(
            RtlSimTlbHandle::create(allocator_, tlb_id, size, TlbMapping::WC),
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

// The handle keeps the mapped address in units of the window size; the window must still report the byte
// address it was configured with. Past 4 GiB the address lies beyond the first window on every arch.
TEST_P(RtlSimTlbWindowFlags, TargetConfigReportsTheConfiguredAddress) {
    auto window = make_window();

    TargetIoWindowConfig target = make_target();
    target.addr = 0x100200100;
    window->configure(target);

    EXPECT_EQ(window->get_target_config().addr, 0x100200100u);
}

// The simulated handle keeps no ordering, so the window itself must report the one it was configured with.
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

INSTANTIATE_TEST_SUITE_P(
    Arch,
    RtlSimTlbWindowFlags,
    ::testing::Values(tt::ARCH::BLACKHOLE, tt::ARCH::QUASAR),
    [](const ::testing::TestParamInfo<tt::ARCH>& info) { return std::string(tt::arch_to_str(info.param)); });

// Minimal host SimulationProtocol for testing create_io_window() sizing without a simulator process.
class FakeSimulationProtocol : public SimulationProtocol {
public:
    explicit FakeSimulationProtocol(tt::ARCH arch) : SimulationProtocol(arch, std::filesystem::path{}) {
        init_tlb_allocator(TEST_BAR0_BASE, /*bar4_base=*/0);
    }

    SimulationBackendType backend_type() const override { return SimulationBackendType::RTL; }

protected:
    std::unique_ptr<IoWindow> create_tlb_window(int tlb_index, size_t size, TlbMapping mapping) override {
        return std::make_unique<RtlSimTlbWindow>(
            RtlSimTlbHandle::create(tlb_allocator_, tlb_index, size, mapping),
            /*communicator=*/nullptr,
            /*resolver=*/nullptr,
            /*soc_descriptor=*/nullptr);
    }

    void tile_read_bytes(tt_xy_pair, uint64_t, void*, size_t) override {}

    void tile_write_bytes(tt_xy_pair, uint64_t, const void*, size_t) override {}
};

// HostIoWindowConfig{} leaves host.size == 0 (delegate size selection to the backend). On Quasar
// simulation, SimulationTlbAllocator has no pools, so SimulationProtocol must resolve 0 to Quasar's
// smallest TLB size class rather than dividing by zero in handle->configure().
TEST(RtlSimTlbWindowQuasar, CreateIoWindowWithZeroHostSizeUsesSmallestSizeClass) {
    FakeSimulationProtocol protocol(tt::ARCH::QUASAR);

    TargetIoWindowConfig target = make_target();
    target.addr = 0x12340;
    const size_t smallest_class = get_architecture_tlbs(tt::ARCH::QUASAR).size_classes.front().size;
    std::unique_ptr<IoWindow> window = protocol.create_io_window(target, HostIoWindowConfig{}, IoOrdering::STRICT);
    ASSERT_NE(window, nullptr);
    // IoWindow::get_size() reports the span reachable from target.addr to the end of the aligned window.
    EXPECT_EQ(window->get_size(), smallest_class - (target.addr % smallest_class));
    EXPECT_EQ(window->get_target_config().addr, target.addr);
}

// Constructing a handle directly with size 0 must fail loudly instead of raising SIGFPE in configure().
TEST(RtlSimTlbWindowQuasar, ZeroSizeHandleThrows) {
    auto allocator = std::make_shared<SimulationTlbAllocator>(TEST_BAR0_BASE, tt::ARCH::QUASAR);
    const int tlb_id = allocator->allocate_tlb_index(0);
    EXPECT_THROW(RtlSimTlbHandle::create(allocator, tlb_id, 0, TlbMapping::WC), std::runtime_error);
}

}  // namespace rtl_sim_tlb_window_test
