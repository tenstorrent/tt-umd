// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// A Quasar TLB window programmed through the driver, used the way a caller would: map it onto a
// system physical address, then load and store through it.
//
// The data cases check that a round trip through one window returns what was written, and that
// reconfiguring a window moves the address its offsets land on. Both read back through the window
// they wrote through, so they do not prove that the window reaches the same address as the driver's
// scalar access. The flag cases check that a window reports WindowFlags::NonCacheable once
// configured with it, that reconfiguring clears or keeps it, and that it sits alongside RELAXED
// ordering. The refusal cases check that a window configured with a coordinate, multicast, a NOC
// selector, an ordering, linking, a static virtual channel, a noncacheable value wider than its bit,
// NonCacheable with Snoop, or an ordering other than RELAXED is refused.
//
// Nothing here proves that the attribute values reach the driver: no documented way exists to read
// an entry's programmed attributes back, and a window with a non-zero attribute cannot be accessed
// on the simulator to observe an effect.
//
// SAFETY. On the emulator a touch of an unproven address can hang the machine for everyone on it.
// The cases write only cold scratch registers that tt-kmd's tools/keraunos_read32.c permits writes
// to, and restore each one afterwards.

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/silicon_tlb_window.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"

using namespace tt::umd;

namespace {

struct ScratchRegister {
    uint64_t address;
    uint32_t test_value;
};

// The cold scratch registers a test may write, each with a distinct value so two offsets that land
// on one register show up as a wrong value.
//
// Register 0 is absent because the tool that established these addresses starts its write list at
// 1. Register 3 is absent because it is not plain storage: it holds the SMC firmware's message
// queue pointer, and a host message sent after a clobber would follow it into an arbitrary address.
constexpr std::array<ScratchRegister, 6> WRITABLE_COLD_SCRATCH = {{
    {0x1202002804ULL, 0xC0FFEE01u},
    {0x1202002808ULL, 0xC0FFEE02u},
    {0x1202002810ULL, 0xC0FFEE04u},
    {0x1202002814ULL, 0xC0FFEE05u},
    {0x1202002818ULL, 0xC0FFEE06u},
    {0x120200281CULL, 0xC0FFEE07u},
}};

// The window's home address, cold scratch 1: the lowest writable register, so every writable
// register sits at a non-negative offset from it, and offset 0 is itself writable.
constexpr uint64_t HOME_SCRATCH = 0x1202002804ULL;

// Open the first Quasar device present, or nullptr when the machine has none.
std::unique_ptr<PCIDevice> open_quasar_device() {
    for (const int device_number : PCIDevice::enumerate_devices()) {
        auto device = std::make_unique<PCIDevice>(device_number);
        if (device->get_arch() == tt::ARCH::QUASAR) {
            return device;
        }
    }
    return nullptr;
}

class QuasarIoWindow : public ::testing::Test {
protected:
    void SetUp() override {
        device_ = open_quasar_device();
        if (device_ == nullptr) {
            GTEST_SKIP() << "No Quasar device present.";
        }

        window_size_ = get_architecture_tlbs(tt::ARCH::QUASAR).size_classes.front().size;

        // The address is flat and already names its target, so no coordinate is set: configuring
        // a Quasar window with one is refused.
        window_ = std::make_unique<SiliconTlbWindow>(*device_, window_size_, TlbMapping::UC, home());

        for (size_t i = 0; i < WRITABLE_COLD_SCRATCH.size(); i++) {
            saved_values_[i] = window_->read32(offset_of(WRITABLE_COLD_SCRATCH[i].address));
        }
    }

    // Leave the scratch bank as the test found it, wherever the case left the window pointing.
    void TearDown() override {
        if (window_ == nullptr) {
            return;
        }
        window_->configure(home());
        for (size_t i = 0; i < WRITABLE_COLD_SCRATCH.size(); i++) {
            window_->write32(offset_of(WRITABLE_COLD_SCRATCH[i].address), saved_values_[i]);
        }
    }

    // The window's configuration that covers the writable scratch registers.
    static tlb_data home() { return at(HOME_SCRATCH); }

    // A window configuration whose offset 0 lands on the given address.
    static tlb_data at(const uint64_t address) {
        tlb_data config;
        config.local_offset = address;
        return config;
    }

    // Offset of a system physical address within the window at home.
    static uint64_t offset_of(const uint64_t address) { return address - HOME_SCRATCH; }

    std::unique_ptr<PCIDevice> device_;
    std::unique_ptr<SiliconTlbWindow> window_;
    uint64_t window_size_ = 0;
    std::array<uint32_t, WRITABLE_COLD_SCRATCH.size()> saved_values_{};
};

// A Quasar window is flat over the system address, so its target names no core.
TargetIoWindowConfig flat_target(WindowFlags flags = WindowFlags::None) {
    TargetIoWindowConfig target;
    target.core_start = tt_xy_pair(0, 0);
    target.addr = HOME_SCRATCH;
    target.noc = NocId::NOC0;
    target.flags = flags;
    return target;
}

// Allocate a window, write through it, read it back, and confirm the data.
TEST_F(QuasarIoWindow, WriteAndReadBackThroughTheWindow) {
    for (const ScratchRegister& reg : WRITABLE_COLD_SCRATCH) {
        window_->write32(offset_of(reg.address), reg.test_value);
    }

    for (const ScratchRegister& reg : WRITABLE_COLD_SCRATCH) {
        EXPECT_EQ(window_->read32(offset_of(reg.address)), reg.test_value)
            << "scratch register at 0x" << std::hex << reg.address;
    }
}

// Reconfiguring a window has to move it: an offset that reached one register before must reach
// the new address afterwards, and the register it left behind must keep its own value. If
// configure() were a no-op, the second write would overwrite cold scratch 1 and the final check
// would catch it. Every address touched, even by a broken configure(), is a writable register.
TEST_F(QuasarIoWindow, ReconfiguringTheWindowMovesWhereItsOffsetsLand) {
    window_->write32(0, 0xC0FFEE01u);

    window_->configure(at(0x1202002808ULL));
    window_->write32(0, 0xC0FFEE02u);
    EXPECT_EQ(window_->read32(0), 0xC0FFEE02u);

    window_->configure(home());
    EXPECT_EQ(window_->read32(0), 0xC0FFEE01u);
    EXPECT_EQ(window_->read32(4), 0xC0FFEE02u);
}

// A window configured with WindowFlags::NonCacheable accepts it and reports it back. This checks
// the window's own record of the flag, not what reached the driver. Snoop is not tested: a Quasar
// window does not advertise it.
//
// The window is deliberately not accessed while the flag is set. ttsim before #1074 aborted the
// whole VM on an access through an entry whose attributes are not zero -- programming it was
// fine, reading through it was not. So the flag is set, checked, and cleared before data moves.
TEST_F(QuasarIoWindow, NonCacheableFlagIsCarriedToTheWindow) {
    TargetIoWindowConfig target = flat_target(WindowFlags::NonCacheable);

    // Relaxed because nothing on this architecture programs ordering, so asking for Strict would
    // promise a guarantee the window was never configured for.
    ASSERT_NO_THROW(window_->configure(target, IoOrdering::RELAXED));
    EXPECT_NE(window_->get_target_config().flags & WindowFlags::NonCacheable, WindowFlags::None)
        << "the window should report the flag it was configured with";

    // Clear it before touching the window again, then confirm the window still works.
    target.flags = WindowFlags::None;
    ASSERT_NO_THROW(window_->configure(target, IoOrdering::RELAXED));
    EXPECT_EQ(window_->get_target_config().flags & WindowFlags::NonCacheable, WindowFlags::None);

    constexpr uint32_t SENTINEL = 0x5000FEEDu;
    window_->write32(offset_of(WRITABLE_COLD_SCRATCH[1].address), SENTINEL);
    EXPECT_EQ(window_->read32(offset_of(WRITABLE_COLD_SCRATCH[1].address)), SENTINEL);
}

// Reconfiguring without the flag clears it rather than leaving the earlier request standing.
TEST_F(QuasarIoWindow, ReconfigureWithoutNonCacheableClearsIt) {
    window_->configure(flat_target(WindowFlags::NonCacheable));

    window_->configure(flat_target());

    EXPECT_EQ(window_->get_target_config().flags, WindowFlags::None);
}

// The tlb_data overload only moves the mapping, so the flags of the last TargetIoWindowConfig stay reported.
TEST_F(QuasarIoWindow, NonCacheableSurvivesTlbDataReconfigure) {
    window_->configure(flat_target(WindowFlags::NonCacheable));

    window_->configure(at(WRITABLE_COLD_SCRATCH[1].address));

    EXPECT_EQ(window_->get_target_config().flags, WindowFlags::NonCacheable);
}

// A supported flag must not carry an unsupported one past the check.
TEST_F(QuasarIoWindow, NonCacheableWithSnoopIsRefused) {
    EXPECT_THROW(window_->configure(flat_target(WindowFlags::NonCacheable | WindowFlags::Snoop)), std::runtime_error);
}

TEST_F(QuasarIoWindow, OrderingDefaultsToRelaxed) {
    window_->configure(flat_target());

    EXPECT_EQ(window_->get_io_ordering(), IoOrdering::RELAXED);
}

// Flags and ordering are independent settings of the same mapping.
TEST_F(QuasarIoWindow, FlagsAreKeptAlongsideRelaxedOrdering) {
    window_->configure(flat_target(WindowFlags::NonCacheable), IoOrdering::RELAXED);

    EXPECT_EQ(window_->get_target_config().flags, WindowFlags::NonCacheable);
    EXPECT_EQ(window_->get_io_ordering(), IoOrdering::RELAXED);
}

// Quasar's TLB entry has no ordering field, so only RELAXED can be honored.
class QuasarIoWindowOrderingRefused : public QuasarIoWindow, public ::testing::WithParamInterface<IoOrdering> {};

TEST_P(QuasarIoWindowOrderingRefused, ConfigureThrows) {
    EXPECT_THROW(window_->configure(flat_target(), GetParam()), std::runtime_error);
}

INSTANTIATE_TEST_SUITE_P(
    QuasarIoWindow,
    QuasarIoWindowOrderingRefused,
    ::testing::Values(IoOrdering::STRICT, IoOrdering::POSTED),
    [](const ::testing::TestParamInfo<IoOrdering>& info) {
        return info.param == IoOrdering::STRICT ? std::string("Strict") : std::string("Posted");
    });

// A window configuration that configure() must refuse: one field set on top of the home address,
// so even a regression that accepted it would map only the scratch block.
struct RefusedConfig {
    const char* name;
    void (*set_field)(tlb_data& config);
};

// A Quasar address is flat and already names its target, so a window configured with a NOC
// coordinate, multicast, NOC selector, ordering, linking or virtual channel is refused rather than
// silently mapped to the flat address alone. A noncacheable value wider than its one bit is refused
// rather than truncated into a different valid attribute.
class QuasarIoWindowRefusal : public QuasarIoWindow, public ::testing::WithParamInterface<RefusedConfig> {};

TEST_P(QuasarIoWindowRefusal, ConfigureIsRefused) {
    tlb_data config = home();
    GetParam().set_field(config);

    EXPECT_THROW(window_->configure(config), std::runtime_error);
}

INSTANTIATE_TEST_SUITE_P(
    QuasarIoWindow,
    QuasarIoWindowRefusal,
    ::testing::Values(
        RefusedConfig{
            "Coordinate",
            [](tlb_data& config) {
                config.x_start = 1;
                config.y_start = 1;
                config.x_end = 1;
                config.y_end = 1;
            }},
        RefusedConfig{"Multicast", [](tlb_data& config) { config.mcast = 1; }},
        RefusedConfig{"NocSelector", [](tlb_data& config) { config.noc_sel = 1; }},
        RefusedConfig{"Ordering", [](tlb_data& config) { config.ordering = tlb_data::Strict; }},
        RefusedConfig{"Linked", [](tlb_data& config) { config.linked = 1; }},
        RefusedConfig{"StaticVc", [](tlb_data& config) { config.static_vc = 1; }},
        RefusedConfig{"NonCacheableOutOfRange", [](tlb_data& config) { config.noncacheable = 2; }}),
    [](const ::testing::TestParamInfo<RefusedConfig>& info) { return std::string(info.param.name); });

}  // namespace
