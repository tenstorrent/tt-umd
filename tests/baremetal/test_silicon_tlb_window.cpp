// SPDX-FileCopyrightText: (c) 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// SiliconTlbWindow's contract (window flags, ordering, size, accesses past the mapping), verified over a
// fake TlbHandle so it needs no card and no simulation build. Accesses land in host memory standing in for
// the device.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "tt-umd/pcie/silicon_tlb_window.hpp"
#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt;
using namespace tt::umd;

namespace silicon_tlb_window_test {

constexpr size_t FAKE_TLB_SIZE = 2 * 1024 * 1024;

// Software-only handle that stores whatever configure() is handed and counts the calls. Given device_memory, it
// maps the configured aligned range of it the way a TLB maps device memory; otherwise the base stays null.
// fail_after_programming makes the next configure() map the new range and then throw without recording it, as a
// failed read-back of the written entry does.
class FakeTlbHandle : public TlbHandle {
public:
    explicit FakeTlbHandle(tt::ARCH arch, std::vector<uint8_t>* device_memory = nullptr) :
        arch_(arch), device_memory_(device_memory) {
        tlb_id_ = 0;
        tlb_size_ = FAKE_TLB_SIZE;
        tlb_mapping_ = TlbMapping::WC;
    }

    void configure(const tlb_data& new_config) override {
        configure_calls++;
        if (device_memory_ != nullptr) {
            tlb_base_ = device_memory_->data() + new_config.local_offset;
        }
        if (fail_after_programming) {
            fail_after_programming = false;
            throw std::runtime_error("TLB entry read-back mismatch");
        }
        tlb_config_ = new_config;
    }

    tt::ARCH get_arch() const override { return arch_; }

    int configure_calls = 0;
    bool fail_after_programming = false;

private:
    void free_tlb() noexcept override {}

    tt::ARCH arch_;
    std::vector<uint8_t>* device_memory_;
};

SiliconTlbWindow make_window(tt::ARCH arch) { return SiliconTlbWindow(std::make_unique<FakeTlbHandle>(arch)); }

TargetIoWindowConfig make_target(WindowFlags flags = WindowFlags::None, tt_xy_pair core = tt_xy_pair(1, 1)) {
    TargetIoWindowConfig target;
    target.core_start = core;
    target.addr = 0x1000;
    target.noc = NocId::NOC0;
    target.flags = flags;
    return target;
}

// A Quasar window is flat over the system address, so its target names no core.
TargetIoWindowConfig make_quasar_target(WindowFlags flags = WindowFlags::None) {
    return make_target(flags, tt_xy_pair(0, 0));
}

// Wormhole's and Blackhole's TLB entries have no field for any window flag, so asking for one is an
// error rather than a transaction that silently lacks the requested attribute.
class SiliconTlbWindowFlagsRefused : public ::testing::TestWithParam<std::tuple<tt::ARCH, WindowFlags>> {};

TEST_P(SiliconTlbWindowFlagsRefused, ConfigureThrows) {
    const auto [arch, flag] = GetParam();
    SiliconTlbWindow window = make_window(arch);

    EXPECT_ANY_THROW(window.configure(make_target(flag)));
}

INSTANTIATE_TEST_SUITE_P(
    SiliconTlbWindowFlags,
    SiliconTlbWindowFlagsRefused,
    ::testing::Combine(
        ::testing::Values(tt::ARCH::WORMHOLE_B0, tt::ARCH::BLACKHOLE),
        ::testing::Values(WindowFlags::Atomic, WindowFlags::Snoop, WindowFlags::NonCacheable)));

TEST(SiliconTlbWindowFlags, TargetWithoutFlagsIsAcceptedOnBlackhole) {
    SiliconTlbWindow window = make_window(tt::ARCH::BLACKHOLE);

    window.configure(make_target());

    EXPECT_EQ(window.get_target_config().flags, WindowFlags::None);
}

TEST(SiliconTlbWindowFlags, NonCacheableIsReportedBackOnQuasar) {
    SiliconTlbWindow window = make_window(tt::ARCH::QUASAR);

    window.configure(make_quasar_target(WindowFlags::NonCacheable));

    EXPECT_EQ(window.get_target_config().flags, WindowFlags::NonCacheable);
}

// Reconfiguring without the flag clears it rather than leaving the earlier request standing.
TEST(SiliconTlbWindowFlags, ReconfigureWithoutNonCacheableClearsItOnQuasar) {
    SiliconTlbWindow window = make_window(tt::ARCH::QUASAR);
    window.configure(make_quasar_target(WindowFlags::NonCacheable));

    window.configure(make_quasar_target());

    EXPECT_EQ(window.get_target_config().flags, WindowFlags::None);
}

// The tlb_data overload only moves the mapping, so the flags of the last TargetIoWindowConfig stay reported.
TEST(SiliconTlbWindowFlags, NonCacheableSurvivesTlbDataReconfigureOnQuasar) {
    SiliconTlbWindow window = make_window(tt::ARCH::QUASAR);
    window.configure(make_quasar_target(WindowFlags::NonCacheable));

    tlb_data config;
    config.local_offset = 0x2000;
    window.configure(config);

    EXPECT_EQ(window.get_target_config().flags, WindowFlags::NonCacheable);
}

// A supported flag must not carry an unsupported one past the check.
TEST(SiliconTlbWindowFlags, NonCacheableWithSnoopIsRefusedOnQuasar) {
    SiliconTlbWindow window = make_window(tt::ARCH::QUASAR);

    EXPECT_ANY_THROW(window.configure(make_quasar_target(WindowFlags::NonCacheable | WindowFlags::Snoop)));
}

TEST(SiliconTlbWindowOrdering, DefaultsToStrictOnBlackhole) {
    SiliconTlbWindow window = make_window(tt::ARCH::BLACKHOLE);

    window.configure(make_target());

    EXPECT_EQ(window.get_io_ordering(), IoOrdering::STRICT);
}

TEST(SiliconTlbWindowOrdering, ExplicitOrderingIsReportedBackOnBlackhole) {
    SiliconTlbWindow window = make_window(tt::ARCH::BLACKHOLE);

    window.configure(make_target(), IoOrdering::POSTED);

    EXPECT_EQ(window.get_io_ordering(), IoOrdering::POSTED);
}

TEST(SiliconTlbWindowOrdering, DefaultsToRelaxedOnQuasar) {
    SiliconTlbWindow window = make_window(tt::ARCH::QUASAR);

    window.configure(make_quasar_target());

    EXPECT_EQ(window.get_io_ordering(), IoOrdering::RELAXED);
}

// Quasar's TLB entry has no ordering field, so only RELAXED can be honored.
class SiliconTlbWindowOrderingRefusedOnQuasar : public ::testing::TestWithParam<IoOrdering> {};

TEST_P(SiliconTlbWindowOrderingRefusedOnQuasar, ConfigureThrows) {
    SiliconTlbWindow window = make_window(tt::ARCH::QUASAR);

    EXPECT_ANY_THROW(window.configure(make_quasar_target(), GetParam()));
}

INSTANTIATE_TEST_SUITE_P(
    SiliconTlbWindowOrdering,
    SiliconTlbWindowOrderingRefusedOnQuasar,
    ::testing::Values(IoOrdering::STRICT, IoOrdering::POSTED));

// Flags and ordering are independent settings of the same mapping.
TEST(SiliconTlbWindowOrdering, FlagsAreKeptAlongsideRelaxedOrderingOnQuasar) {
    SiliconTlbWindow window = make_window(tt::ARCH::QUASAR);

    window.configure(make_quasar_target(WindowFlags::NonCacheable), IoOrdering::RELAXED);

    EXPECT_EQ(window.get_target_config().flags, WindowFlags::NonCacheable);
    EXPECT_EQ(window.get_io_ordering(), IoOrdering::RELAXED);
}

// An unaligned target places the window base partway into the 2 MiB mapping, yet the window still
// spans the full TLB size from there.
struct UnalignedTarget {
    uint64_t addr;
    uint64_t expected_base_address;
};

class SiliconTlbWindowSize : public ::testing::TestWithParam<UnalignedTarget> {};

TEST_P(SiliconTlbWindowSize, SizeIsTheTlbSizeFromAnyBase) {
    SiliconTlbWindow window = make_window(tt::ARCH::BLACKHOLE);

    tlb_data config;
    config.local_offset = GetParam().addr;
    config.x_end = 1;
    config.y_end = 1;
    window.configure(config);

    EXPECT_EQ(window.get_base_address(), GetParam().expected_base_address);
    EXPECT_EQ(window.get_size(), 0x200000u);
}

INSTANTIATE_TEST_SUITE_P(
    SiliconTlbWindow,
    SiliconTlbWindowSize,
    ::testing::Values(
        UnalignedTarget{0x0, 0x0},
        UnalignedTarget{0x1000, 0x1000},
        UnalignedTarget{0x1FFFFC, 0x1FFFFC},
        UnalignedTarget{0x200010, 0x200010}));

// A window based 0x100 bytes short of the 2 MiB boundary, over host memory covering the first two 2 MiB
// ranges of the device. Accesses from offset 0x100 on lie past the window's own mapping.
class SiliconTlbWindowPastMapping : public ::testing::Test {
protected:
    static constexpr uint64_t BASE_ADDR = 0x1FFF00;

    SiliconTlbWindowPastMapping() :
        device_memory_(2 * FAKE_TLB_SIZE, 0),
        window_(std::make_unique<FakeTlbHandle>(tt::ARCH::BLACKHOLE, &device_memory_)) {
        tlb_data config;
        config.local_offset = BASE_ADDR;
        window_.configure(config);
    }

    std::vector<uint8_t> device_bytes(uint64_t addr, size_t size) const {
        return std::vector<uint8_t>(device_memory_.begin() + addr, device_memory_.begin() + addr + size);
    }

    std::vector<uint8_t> device_memory_;
    SiliconTlbWindow window_;
};

const std::vector<uint8_t> PATTERN = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};

TEST_F(SiliconTlbWindowPastMapping, WriteBlockAcrossTheBoundaryLandsContiguously) {
    window_.write_block(0xFC, PATTERN.data(), PATTERN.size());

    EXPECT_EQ(device_bytes(0x1FFFFC, 8), PATTERN);
}

TEST_F(SiliconTlbWindowPastMapping, ReadBlockAcrossTheBoundaryReadsContiguously) {
    std::copy(PATTERN.begin(), PATTERN.end(), device_memory_.begin() + 0x1FFFFC);
    std::vector<uint8_t> readback(8, 0);

    window_.read_block(0xFC, readback.data(), readback.size());

    EXPECT_EQ(readback, PATTERN);
}

TEST_F(SiliconTlbWindowPastMapping, WriteAlignedAcrossTheBoundaryLandsContiguously) {
    window_.write_aligned(0xFC, PATTERN.data(), PATTERN.size());

    EXPECT_EQ(device_bytes(0x1FFFFC, 8), PATTERN);
}

TEST_F(SiliconTlbWindowPastMapping, ReadAlignedAcrossTheBoundaryReadsContiguously) {
    std::copy(PATTERN.begin(), PATTERN.end(), device_memory_.begin() + 0x1FFFFC);
    std::vector<uint8_t> readback(8, 0);

    window_.read_aligned(0xFC, readback.data(), readback.size());

    EXPECT_EQ(readback, PATTERN);
}

// The last bytes of the window lie in the next 2 MiB range, where the window's base is not mapped.
TEST_F(SiliconTlbWindowPastMapping, Write32AtTheEndOfTheWindowRoundTrips) {
    window_.write32(0x1FFFFC, 0xA5A5F00D);

    EXPECT_EQ(window_.read32(0x1FFFFC), 0xA5A5F00Du);
    EXPECT_EQ(device_bytes(0x3FFEFC, 4), (std::vector<uint8_t>{0x0D, 0xF0, 0xA5, 0xA5}));
}

// One 32-bit access cannot be split across two mappings.
TEST_F(SiliconTlbWindowPastMapping, Write32StraddlingTheBoundaryThrows) { EXPECT_ANY_THROW(window_.write32(0xFE, 0)); }

// An unaligned access wholly inside the next range crosses no boundary, so it is not refused.
TEST_F(SiliconTlbWindowPastMapping, UnalignedWrite32InsideTheNextRangeLands) {
    window_.write32(0x102, 0xA5A5F00D);

    EXPECT_EQ(device_bytes(0x200002, 4), (std::vector<uint8_t>{0x0D, 0xF0, 0xA5, 0xA5}));
}

TEST_F(SiliconTlbWindowPastMapping, AccessPastTheMappingKeepsTheConfiguredTarget) {
    window_.write_block(0xFC, PATTERN.data(), PATTERN.size());

    EXPECT_EQ(window_.get_base_address(), 0x1FFF00u);
    EXPECT_EQ(window_.get_target_config().addr, 0x1FFF00u);
    EXPECT_EQ(window_.read32(0xFC), 0x44332211u);
}

// The entry is moved only when an access needs another range, and is not moved back after a split.
TEST_F(SiliconTlbWindowPastMapping, EntryIsReprogrammedOnlyOnARangeChange) {
    auto& handle = dynamic_cast<FakeTlbHandle&>(window_.handle_ref());
    handle.configure_calls = 0;

    window_.write_block(0xFC, PATTERN.data(), PATTERN.size());
    window_.write32(0x100, 0);

    EXPECT_EQ(handle.configure_calls, 1);
}

// An access that fails past the mapping (SIGBUS, timeout) can leave the entry on the next range. The window
// still reports, and accesses, the base it was configured to.
TEST_F(SiliconTlbWindowPastMapping, EntryLeftOnTheNextRangeKeepsTheConfiguredTarget) {
    tlb_data next_range;
    next_range.local_offset = 0x200000;
    window_.handle_ref().configure(next_range);

    window_.write32(0, 0xA5A5F00D);

    EXPECT_EQ(window_.get_base_address(), 0x1FFF00u);
    EXPECT_EQ(window_.get_target_config().addr, 0x1FFF00u);
    EXPECT_EQ(device_bytes(0x1FFF00, 4), (std::vector<uint8_t>{0x0D, 0xF0, 0xA5, 0xA5}));
}

// A remap that throws after moving the entry leaves the handle reporting the base range. The next access at the
// base must reprogram the entry rather than trust the handle, or it lands in the next range.
TEST_F(SiliconTlbWindowPastMapping, AccessAfterAFailedRemapLandsAtTheBase) {
    dynamic_cast<FakeTlbHandle&>(window_.handle_ref()).fail_after_programming = true;
    EXPECT_THROW(window_.write_block(0xFC, PATTERN.data(), PATTERN.size()), std::runtime_error);

    window_.write32(0, 0xA5A5F00D);

    EXPECT_EQ(device_bytes(0x1FFF00, 4), (std::vector<uint8_t>{0x0D, 0xF0, 0xA5, 0xA5}));
}

TEST_F(SiliconTlbWindowPastMapping, AccessPastTheWindowSizeThrows) {
    uint8_t byte = 0;

    EXPECT_THROW(window_.read_block(0x200000, &byte, 1), std::out_of_range);
}

}  // namespace silicon_tlb_window_test
