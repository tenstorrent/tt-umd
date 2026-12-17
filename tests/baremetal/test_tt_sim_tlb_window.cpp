// SPDX-FileCopyrightText: (c) 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "pcie/simulation_tlb_allocator.hpp"
#include "pcie/tt_sim_tlb_handle.hpp"
#include "pcie/tt_sim_tlb_window.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt;
using namespace tt::umd;

namespace tt_sim_tlb_window_test {

constexpr size_t SIZE_4GB = 4ULL * 1024 * 1024 * 1024;

// A window based 2 bytes short of its 4GB boundary, so a scalar or register access at offset 0 straddles it.
// Quasar's handle programs no TLB registers, so the window is built with a null communicator; every access here
// is refused before it reaches the simulator.
class TTSimTlbWindowBoundary : public ::testing::Test {
protected:
    TTSimTlbWindowBoundary() {
        auto allocator = std::make_shared<SimulationTlbAllocator>(0, tt::ARCH::QUASAR);
        const int tlb_id = allocator->allocate_tlb_index(SIZE_4GB);
        window_ = std::make_unique<TTSimTlbWindow>(
            TTSimTlbHandle::create(allocator, /*communicator=*/nullptr, tlb_id, SIZE_4GB, TlbMapping::WC),
            /*communicator=*/nullptr);

        TargetIoWindowConfig target;
        target.core_start = tt_xy_pair(1, 1);
        target.addr = SIZE_4GB - 2;
        target.noc = NocId::NOC0;
        window_->configure(target);
    }

    std::unique_ptr<IoWindow> window_;
};

TEST_F(TTSimTlbWindowBoundary, Write32StraddlingTheBoundaryThrows) {
    EXPECT_THROW(window_->write32(0, 0), error::UmdException<error::RuntimeError>);
}

TEST_F(TTSimTlbWindowBoundary, Read64StraddlingTheBoundaryThrows) {
    EXPECT_THROW(window_->read64(0), error::UmdException<error::RuntimeError>);
}

TEST_F(TTSimTlbWindowBoundary, WriteAlignedWordStraddlingTheBoundaryThrows) {
    const uint32_t data[2] = {};
    EXPECT_THROW(window_->write_aligned(0, data, sizeof(data)), error::UmdException<error::RuntimeError>);
}

TEST_F(TTSimTlbWindowBoundary, ReadAlignedWordStraddlingTheBoundaryThrows) {
    uint32_t data[2] = {};
    EXPECT_THROW(window_->read_aligned(0, data, sizeof(data)), error::UmdException<error::RuntimeError>);
}

}  // namespace tt_sim_tlb_window_test
