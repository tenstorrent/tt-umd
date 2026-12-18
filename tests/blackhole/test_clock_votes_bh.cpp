// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <vector>

#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"

using namespace tt::umd;

namespace {

// Each TTDevice holds its own KMD handle, so each one casts its own clock vote.
std::unique_ptr<TTDevice> open_voting_device(int pci_device_id) {
    std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
    tt_device->init_firmware();
    return tt_device;
}

bool clock_is_a_kmd_vote(TTDevice* tt_device) {
    PcieInterface* pcie = tt_device->get_pcie_interface();
    return pcie != nullptr && pcie->supports_power_state_requests();
}

}  // namespace

// Another handle holds the clock at maximum, so an IDLE request from this handle can't lower it and must not
// wait the AICLK timeout (200 ms) for it to come down.
TEST(BlackholeClockVotes, IdleRequestReturnsWhileAnotherHandleHoldsMaximum) {
    for (int pci_device_id : PCIDevice::enumerate_devices()) {
        std::unique_ptr<TTDevice> holder = open_voting_device(pci_device_id);
        if (!clock_is_a_kmd_vote(holder.get())) {
            GTEST_SKIP() << "The KMD does not take power state requests.";
        }
        std::unique_ptr<TTDevice> idler = open_voting_device(pci_device_id);
        holder->set_clock_state(ClockState::BUSY);

        const auto start = std::chrono::steady_clock::now();
        idler->set_clock_state(ClockState::IDLE);
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(100));

        EXPECT_GT(idler->get_clock_freq(), blackhole::AICLK_IDLE_VAL);
    }
}

// A caller that can start work at the idle clock requests BUSY without waiting, and waits later only if it needs to.
TEST(BlackholeClockVotes, BusyRequestWithoutWaitThenExplicitWait) {
    for (int pci_device_id : PCIDevice::enumerate_devices()) {
        std::unique_ptr<TTDevice> tt_device = open_voting_device(pci_device_id);

        tt_device->set_clock_state(ClockState::BUSY, NocId::DEFAULT_NOC, ClockWait::NONE);
        tt_device->wait_for_clock_state(ClockState::BUSY);

        EXPECT_GT(tt_device->get_clock_freq(), blackhole::AICLK_IDLE_VAL);
    }
}
