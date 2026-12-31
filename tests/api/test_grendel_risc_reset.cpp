// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Holds and releases the DM cores and TRISCs of a Grendel Tensix tile through TTDevice.
//
// These need a Grendel device bound to the driver and skip when there is none. The DM uncore, and
// RiscType::ALL which includes it, are never selected: ttsim ends the process when the uncore is put
// into reset. tests/baremetal/test_grendel_risc_reset.cpp covers it.
//
// ttsim does not program the NOC window these registers are reached through and ends the process on the
// first access, so the ttsim-qemu CI job leaves this suite out. On ttsim the same resets are covered in
// process, by the Quasar cases of tests/api/test_ttsim_device_io.cpp.

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/risc_type.hpp"

using namespace tt::umd;

namespace {

class GrendelRiscResetTest : public ::testing::Test {
protected:
    void SetUp() override {
        for (int device_id : PCIDevice::enumerate_devices()) {
            if (PCIDevice(device_id).get_arch() == tt::ARCH::QUASAR) {
                device_ = create_tt_device(device_id, IODeviceType::PCIe);
                break;
            }
        }
        if (device_ == nullptr) {
            GTEST_SKIP() << "No Grendel device is bound to the driver.";
        }

        device_->init_device();
        core_ = device_->get_soc_descriptor().get_cores(tt::CoreType::TENSIX, tt::CoordSystem::TRANSLATED).at(0);
        device_->assert_risc_reset(core_, RiscType::ALL_NEO);

        // Every core is to start at L1 address 0, where a jump to itself keeps it off everything else. The
        // TRISCs are pointed there below. The DM cores rely on their reset vectors (0x0300'0000 + 8 * core)
        // still having their reset value of 0: ttsim does not model those registers, so they are not written.
        device_->read_data(&original_code_, core_, 0, sizeof(original_code_));
        constexpr uint32_t jump_to_self = 0x0000006F;
        device_->write_data(&jump_to_self, core_, 0, sizeof(jump_to_self));
        for (uint32_t neo = 0; neo < 4; neo++) {
            for (uint32_t trisc = 0; trisc < 4; trisc++) {
                write_neo_register(neo, TRISC0_RESET_PC + 4 * trisc, 0);
            }
            write_neo_register(neo, TRISC_RESET_PC_OVERRIDE, 0xF);
        }
        prepared_ = true;
    }

    void TearDown() override {
        if (!prepared_) {
            return;
        }
        device_->assert_risc_reset(core_, RiscType::ALL_NEO);
        for (uint32_t neo = 0; neo < 4; neo++) {
            write_neo_register(neo, TRISC_RESET_PC_OVERRIDE, 0);
        }
        device_->write_data(&original_code_, core_, 0, sizeof(original_code_));
    }

    void write_neo_register(uint32_t neo, uint64_t neo0_address, uint32_t value) {
        device_->write_ctrl(&value, core_, neo0_address + 0x10000 * neo, sizeof(value));
    }

    /** The DM cores and TRISCs that are held in reset. */
    RiscType held_riscs() { return device_->get_risc_reset_state(core_) & RiscType::ALL_NEO; }

    static constexpr uint64_t TRISC0_RESET_PC = 0x01800100;
    static constexpr uint64_t TRISC_RESET_PC_OVERRIDE = 0x01800110;

    std::unique_ptr<TTDevice> device_;
    CoreCoord core_;
    uint32_t original_code_ = 0;
    bool prepared_ = false;
};

TEST_F(GrendelRiscResetTest, ReleasesAndHoldsOneDmCore) {
    device_->deassert_risc_reset(core_, RiscType::DM2);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO & ~RiscType::DM2);

    device_->assert_risc_reset(core_, RiscType::DM2);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO);
}

TEST_F(GrendelRiscResetTest, ReleasesAndHoldsAllDmCores) {
    device_->deassert_risc_reset(core_, RiscType::ALL_NEO_DMS);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO_TRISCS);

    device_->assert_risc_reset(core_, RiscType::ALL_NEO_DMS);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO);
}

TEST_F(GrendelRiscResetTest, ReleasesAndHoldsOneTrisc) {
    device_->deassert_risc_reset(core_, RiscType::NEO2_TRISC1);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO & ~RiscType::NEO2_TRISC1);

    device_->assert_risc_reset(core_, RiscType::NEO2_TRISC1);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO);
}

TEST_F(GrendelRiscResetTest, ReleasesAndHoldsAllTriscsOfOneNeo) {
    device_->deassert_risc_reset(core_, RiscType::ALL_NEO1_TRISCS);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO & ~RiscType::ALL_NEO1_TRISCS);

    device_->assert_risc_reset(core_, RiscType::ALL_NEO1_TRISCS);
    EXPECT_EQ(held_riscs(), RiscType::ALL_NEO);
}

}  // namespace
