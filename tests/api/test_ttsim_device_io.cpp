// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Tests that verify write_data/read_data (TLB-based path) and
// tile_wr_bytes/tile_rd_bytes (direct simulator API) produce consistent results, plus the
// explicitly allocated 4GB TLB window (BAR4) path on Blackhole.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "pcie/io_window_reconfigure.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/system_memory/system_memory_buffer.hpp"
#include "tt-umd/tt_device/simulation_device_factory.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/tt_sim_protocol.hpp"
#include "tt_device/simulation_device_factory_internal.hpp"

namespace tt::umd {

// Opens the simulator named by TT_UMD_SIMULATOR. Creating the device is arch-agnostic; what is not
// is the simulator's direct tile API, so the skip for that lives in the fixture whose tests need it.
class TTSimDeviceFixtureBase : public ::testing::Test {
protected:
    void SetUp() override {
        const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
        if (simulator_path == nullptr) {
            GTEST_SKIP() << "TT_UMD_SIMULATOR is not set. Skipping TTSim device IO tests.";
        }
        tt_device = create_simulation_tt_device(simulator_path);
        if (get_tt_sim_protocol(*tt_device) == nullptr) {
            GTEST_SKIP() << "TT_UMD_SIMULATOR does not point to a TTSim simulator. Skipping TTSim device IO tests.";
        }
    }

    void TearDown() override {
        if (tt_device) {
            tt_device.reset();
        }
    }

    // Build a byte vector of `size` elements where byte[i] = fn(i).
    template <typename Fn>
    static std::vector<uint8_t> make_pattern(size_t size, Fn fn) {
        std::vector<uint8_t> v(size);
        for (size_t i = 0; i < size; ++i) {
            v[i] = static_cast<uint8_t>(fn(i));
        }
        return v;
    }

    // The simulator's tile API takes 32-bit coordinates and sizes.
    void tile_read(const tt_xy_pair& core, uint64_t addr, void* data, size_t size) {
        communicator()->tile_read_bytes(
            static_cast<uint32_t>(core.x), static_cast<uint32_t>(core.y), addr, data, static_cast<uint32_t>(size));
    }

    void tile_write(const tt_xy_pair& core, uint64_t addr, const void* data, size_t size) {
        communicator()->tile_write_bytes(
            static_cast<uint32_t>(core.x), static_cast<uint32_t>(core.y), addr, data, static_cast<uint32_t>(size));
    }

    TTSimCommunicator* communicator() { return get_tt_sim_protocol(*tt_device)->get_communicator(); }

    std::unique_ptr<TTDevice> tt_device;
};

// For the tests that cross-check UMD's I/O against the simulator's direct tile API. TTSim no longer
// supports that API on Wormhole and Blackhole, where I/O routes through a cached TLB window
// instead, so these tests only run on Quasar.
class TTSimDeviceIOFixture : public TTSimDeviceFixtureBase {
protected:
    void SetUp() override {
        TTSimDeviceFixtureBase::SetUp();
        // GTEST_SKIP() returns from the function it appears in, so a skip in the base leaves
        // tt_device null here rather than ending SetUp outright.
        if (IsSkipped()) {
            return;
        }

        const tt::ARCH arch = tt_device->get_soc_descriptor().get_arch();
        if (arch == tt::ARCH::WORMHOLE_B0 || arch == tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "tile_wr_bytes/tile_rd_bytes are no longer supported on TTSim for arch "
                         << tt::arch_to_str(arch);
        }
    }
};

// For the tests that only use UMD's own accessors. Keeping them off TTSimDeviceIOFixture is what
// makes them runnable at all: they are Blackhole-only, which that fixture skips.
class TTSimTlbWindowFixture : public TTSimDeviceFixtureBase {};

// For the tests of the device's own components, which every simulated architecture provides.
class TTSimDeviceFixture : public TTSimDeviceFixtureBase {
protected:
    CoreCoord first_tensix_core() {
        return tt_device->get_soc_descriptor().get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED).at(0);
    }

    /**
     * Puts a jump to itself at L1 address 0, which keeps a core that starts there off everything else.
     * TTSim starts the DM cores there.
     */
    void write_jump_to_self(const CoreCoord& core) {
        constexpr uint32_t jump_to_self = 0x0000006F;
        tt_device->write_data(&jump_to_self, core, 0, sizeof(jump_to_self));
    }
};

// A simulated device reaches host memory, so it has an allocator.
TEST_F(TTSimDeviceFixture, HasSystemMemoryAllocator) {
    SystemMemoryAllocator* allocator = tt_device->get_system_memory_allocator();
    ASSERT_NE(allocator, nullptr);

    EXPECT_NE(allocator->allocate_buffer(4096), nullptr);
}

// Every simulated architecture serves a window created without an explicit ordering.
TEST_F(TTSimDeviceFixture, CreateIoWindowWithoutOrderingReadsAndWrites) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    const tt_xy_pair core =
        soc.translate_coord_to(soc.get_cores(CoreType::TENSIX).at(0), CoordSystem::TRANSLATED).to_pair();

    std::unique_ptr<IoWindow> window = tt_device->create_io_window({.core_start = core, .addr = 0x100}, {.size = 4096});
    ASSERT_NE(window, nullptr);

    window->write32(0, 0xCAFEF00D);
    EXPECT_EQ(window->read32(0), 0xCAFEF00D);
}

// A write-combined window of the requested size is served on every simulated architecture.
TEST_F(TTSimDeviceFixture, CreateWriteCombinedIoWindowReadsAndWrites) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    const tt_xy_pair core =
        soc.translate_coord_to(soc.get_cores(CoreType::TENSIX).at(0), CoordSystem::TRANSLATED).to_pair();
    constexpr size_t size_2mb = 2ULL * 1024ULL * 1024ULL;

    std::unique_ptr<IoWindow> window = tt_device->create_io_window(
        {.core_start = core, .addr = 0x200}, {.mapping = HostMemoryCaching::WC, .size = size_2mb});
    ASSERT_NE(window, nullptr);
    EXPECT_GE(window->get_size(), size_2mb);
    EXPECT_EQ(window->get_memory_caching_type(), HostMemoryCaching::WC);

    window->write32(0, 0);
    ASSERT_EQ(window->read32(0), 0u);
    window->write32(0, 0x1234ABCD);
    EXPECT_EQ(window->read32(0), 0x1234ABCDu);
}

// A TTSim window carries no transaction attribute beyond the direction, so asking for one is refused
// rather than silently dropped.
TEST_F(TTSimDeviceFixture, CreateIoWindowWithSnoopThrows) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    const tt_xy_pair core =
        soc.translate_coord_to(soc.get_cores(CoreType::TENSIX).at(0), CoordSystem::TRANSLATED).to_pair();

    EXPECT_ANY_THROW(
        tt_device->create_io_window({.core_start = core, .addr = 0x300, .flags = WindowFlags::Snoop}, {.size = 4096}));
}

// Quasar's TRISC resets are not in the register that holds the DM resets, so holding the TRISCs leaves
// released DM cores running.
TEST_F(TTSimDeviceFixture, QuasarHoldingTriscsLeavesDmCoresReleased) {
    if (tt_device->get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Checks the resets of a Quasar tile.";
    }
    const CoreCoord core = first_tensix_core();
    tt_device->assert_risc_reset(core, RiscType::ALL_NEO_DMS);
    write_jump_to_self(core);
    tt_device->deassert_risc_reset(core, RiscType::ALL_NEO_DMS);

    tt_device->assert_risc_reset(core, RiscType::ALL_NEO_TRISCS);

    EXPECT_EQ(tt_device->get_risc_reset_state(core) & RiscType::ALL_NEO, RiscType::ALL_NEO_TRISCS);
    tt_device->assert_risc_reset(core, RiscType::ALL_NEO_DMS);
}

TEST_F(TTSimDeviceFixture, QuasarReleasesAndHoldsOneTrisc) {
    if (tt_device->get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Checks the resets of a Quasar tile.";
    }
    const CoreCoord core = first_tensix_core();
    tt_device->assert_risc_reset(core, RiscType::ALL_NEO);
    write_jump_to_self(core);
    // Makes TRISC1 of Neo 2 start at that jump.
    constexpr uint64_t neo2_trisc1_reset_pc = 0x01820104;
    constexpr uint64_t neo2_trisc_reset_pc_override = 0x01820110;
    constexpr uint32_t start_address = 0;
    constexpr uint32_t override_trisc1 = 0x2;
    tt_device->write_ctrl(&start_address, core, neo2_trisc1_reset_pc, sizeof(start_address));
    tt_device->write_ctrl(&override_trisc1, core, neo2_trisc_reset_pc_override, sizeof(override_trisc1));

    tt_device->deassert_risc_reset(core, RiscType::NEO2_TRISC1);
    EXPECT_EQ(tt_device->get_risc_reset_state(core) & RiscType::ALL_NEO, RiscType::ALL_NEO & ~RiscType::NEO2_TRISC1);

    tt_device->assert_risc_reset(core, RiscType::NEO2_TRISC1);
    EXPECT_EQ(tt_device->get_risc_reset_state(core) & RiscType::ALL_NEO, RiscType::ALL_NEO);
}

TEST_F(TTSimDeviceFixture, QuasarReleasesAndHoldsOneDmCore) {
    if (tt_device->get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Checks the resets of a Quasar tile.";
    }
    const CoreCoord core = first_tensix_core();
    tt_device->assert_risc_reset(core, RiscType::ALL_NEO);
    write_jump_to_self(core);

    tt_device->deassert_risc_reset(core, RiscType::DM2);
    EXPECT_EQ(tt_device->get_risc_reset_state(core) & RiscType::ALL_NEO, RiscType::ALL_NEO & ~RiscType::DM2);

    tt_device->assert_risc_reset(core, RiscType::DM2);
    EXPECT_EQ(tt_device->get_risc_reset_state(core) & RiscType::ALL_NEO, RiscType::ALL_NEO);
}

// The second thread stands in for the simulator's other users, such as the thread serving an attached client's
// accesses, which take the device lock.
TEST_F(TTSimDeviceFixture, QuasarDmResetKeepsChangesMadeUnderTheDeviceLock) {
    if (tt_device->get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Checks the resets of a Quasar tile.";
    }
    const CoreCoord core = first_tensix_core();
    tt_device->assert_risc_reset(core, RiscType::ALL_NEO_DMS);
    write_jump_to_self(core);

    std::future<int> lost_changes = std::async(std::launch::async, [&] {
        constexpr uint64_t tile_reset = 0x030179B0;
        constexpr uint64_t dm1_released = 0x0200;
        TTSimProtocol* protocol = get_tt_sim_protocol(*tt_device);
        uint64_t last_written = 0;
        int lost = 0;
        for (int i = 0; i < 1000; i++) {
            const std::lock_guard<std::recursive_mutex> lock(protocol->get_device_lock());
            uint64_t value = 0;
            protocol->read_ctrl(
                &value, core.to_pair(), tile_reset, sizeof(value), NocId::NOC0, RegisterAccessWidth::BITS64);
            if ((value & dm1_released) != last_written) {
                lost++;
            }
            value ^= dm1_released;
            protocol->write_ctrl(
                &value, core.to_pair(), tile_reset, sizeof(value), NocId::NOC0, RegisterAccessWidth::BITS64);
            last_written = value & dm1_released;
        }
        return lost;
    });
    while (lost_changes.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        tt_device->deassert_risc_reset(core, RiscType::DM0);
        tt_device->assert_risc_reset(core, RiscType::DM0);
    }

    EXPECT_EQ(lost_changes.get(), 0);
    tt_device->assert_risc_reset(core, RiscType::ALL_NEO_DMS);
}

// TTSim ends the process when the DM uncore is put into reset, so a caller's uncore flags do nothing.
TEST_F(TTSimDeviceFixture, QuasarUncoreResetHasNoEffect) {
    if (tt_device->get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Checks the resets of a Quasar tile.";
    }
    const CoreCoord core = first_tensix_core();

    tt_device->assert_risc_reset(core, RiscType::ALL_NEO_DMS_UNCORE);

    EXPECT_EQ(tt_device->get_risc_reset_state(core) & RiscType::NEO_DM_UNCORE, RiscType::NONE);
}

TEST_F(TTSimDeviceFixture, QuasarAssertAllHoldsEveryCoreButNotTheUncore) {
    if (tt_device->get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Checks the resets of a Quasar tile.";
    }
    const CoreCoord core = first_tensix_core();
    tt_device->assert_risc_reset(core, RiscType::ALL_NEO_DMS);
    write_jump_to_self(core);
    tt_device->deassert_risc_reset(core, RiscType::ALL_NEO_DMS);

    tt_device->assert_risc_reset(core, RiscType::ALL);

    EXPECT_EQ(tt_device->get_risc_reset_state(core) & (RiscType::ALL_NEO | RiscType::NEO_DM_UNCORE), RiscType::ALL_NEO);
}

// The simulator has no ordering to give up, so every ordering is accepted.
class TTSimIoWindowOrdering : public TTSimDeviceFixtureBase, public ::testing::WithParamInterface<IoOrdering> {};

TEST_P(TTSimIoWindowOrdering, CreateIoWindowReadsAndWrites) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    const tt_xy_pair core =
        soc.translate_coord_to(soc.get_cores(CoreType::TENSIX).at(0), CoordSystem::TRANSLATED).to_pair();

    std::unique_ptr<IoWindow> window =
        tt_device->create_io_window({.core_start = core, .addr = 0x400}, {.size = 4096}, GetParam());
    ASSERT_NE(window, nullptr);
    EXPECT_EQ(window->get_io_ordering(), GetParam());

    window->write32(0, 0);
    ASSERT_EQ(window->read32(0), 0u);
    window->write32(0, 0x5EED1234);
    EXPECT_EQ(window->read32(0), 0x5EED1234u);
}

INSTANTIATE_TEST_SUITE_P(
    TTSimIoWindow,
    TTSimIoWindowOrdering,
    ::testing::Values(IoOrdering::RELAXED, IoOrdering::STRICT, IoOrdering::POSTED));

// ---------------------------------------------------------------------------
// write_data (TLB path) → tile_rd_bytes (direct path)
// ---------------------------------------------------------------------------

// Write a pattern via the TLB path, read it back via tile_rd_bytes and compare.
TEST_F(TTSimDeviceIOFixture, WriteToDeviceReadByTileRdBytes) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 1024;
    constexpr uint64_t addr = 0x100;

    auto write_data = make_pattern(data_size, [](size_t i) { return i % 256; });

    tt_device->write_data(write_data.data(), core, addr, data_size);

    std::vector<uint8_t> read_data(data_size, 0);
    tile_read(core, addr, read_data.data(), data_size);

    EXPECT_EQ(write_data, read_data);
}

// Write zeros via TLB then a pattern via TLB; confirm tile_rd_bytes sees each state.
TEST_F(TTSimDeviceIOFixture, WriteToDeviceZeroThenPatternReadByTileRdBytes) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 256;
    constexpr uint64_t addr = 0x200;

    std::vector<uint8_t> zeros(data_size, 0);
    auto pattern = make_pattern(data_size, [](size_t i) { return i % 256; });

    // First write zeros.
    tt_device->write_data(zeros.data(), core, addr, data_size);

    std::vector<uint8_t> read_zeros(data_size, 0xFF);
    tile_read(core, addr, read_zeros.data(), data_size);
    EXPECT_EQ(zeros, read_zeros) << "tile_rd_bytes should see zeros after write_to_device wrote zeros";

    // Then write the pattern.
    tt_device->write_data(pattern.data(), core, addr, data_size);

    std::vector<uint8_t> read_pattern(data_size, 0);
    tile_read(core, addr, read_pattern.data(), data_size);
    EXPECT_EQ(pattern, read_pattern) << "tile_rd_bytes should see pattern after write_to_device wrote pattern";
}

// Large write (4 KB) via TLB path, read back via tile_rd_bytes.
TEST_F(TTSimDeviceIOFixture, LargeWriteToDeviceReadByTileRdBytes) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 4 * 1024;
    constexpr uint64_t addr = 0x0;

    auto write_data = make_pattern(data_size, [](size_t i) { return i % 256; });

    tt_device->write_data(write_data.data(), core, addr, data_size);

    std::vector<uint8_t> read_data(data_size, 0);
    tile_read(core, addr, read_data.data(), data_size);

    EXPECT_EQ(write_data, read_data);
}

// ---------------------------------------------------------------------------
// tile_wr_bytes (direct path) → read_data (TLB path)
// ---------------------------------------------------------------------------

// Write a pattern via tile_wr_bytes, read it back via read_data and compare.
TEST_F(TTSimDeviceIOFixture, TileWrBytesReadByReadFromDevice) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 1024;
    constexpr uint64_t addr = 0x300;

    auto write_data = make_pattern(data_size, [](size_t i) { return (i * 3 + 7) % 256; });

    tile_write(core, addr, write_data.data(), data_size);

    std::vector<uint8_t> read_data(data_size, 0);
    tt_device->read_data(read_data.data(), core, addr, data_size);

    EXPECT_EQ(write_data, read_data);
}

// Write zeros via tile_wr_bytes then a pattern; confirm read_data sees each state.
TEST_F(TTSimDeviceIOFixture, TileWrBytesZeroThenPatternReadByReadFromDevice) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 256;
    constexpr uint64_t addr = 0x400;

    std::vector<uint8_t> zeros(data_size, 0);
    auto pattern = make_pattern(data_size, [](size_t i) { return 255 - i % 256; });

    // First write zeros.
    tile_write(core, addr, zeros.data(), data_size);

    std::vector<uint8_t> read_zeros(data_size, 0xFF);
    tt_device->read_data(read_zeros.data(), core, addr, data_size);
    EXPECT_EQ(zeros, read_zeros) << "read_from_device should see zeros after tile_wr_bytes wrote zeros";

    // Then write the pattern.
    tile_write(core, addr, pattern.data(), data_size);

    std::vector<uint8_t> read_pattern(data_size, 0);
    tt_device->read_data(read_pattern.data(), core, addr, data_size);
    EXPECT_EQ(pattern, read_pattern) << "read_from_device should see pattern after tile_wr_bytes wrote pattern";
}

// Large write (4 KB) via tile_wr_bytes, read back via read_data.
TEST_F(TTSimDeviceIOFixture, LargeTileWrBytesReadByReadFromDevice) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 4 * 1024;
    constexpr uint64_t addr = 0x0;

    auto write_data = make_pattern(data_size, [](size_t i) { return 255 - i % 256; });

    tile_write(core, addr, write_data.data(), data_size);

    std::vector<uint8_t> read_data(data_size, 0);
    tt_device->read_data(read_data.data(), core, addr, data_size);

    EXPECT_EQ(write_data, read_data);
}

// ---------------------------------------------------------------------------
// Cross-API consistency: both read paths must agree after a single write
// ---------------------------------------------------------------------------

// Write via TLB; both read_data and tile_rd_bytes must return the same data.
TEST_F(TTSimDeviceIOFixture, WriteToDeviceBothReadsConsistent) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 256;
    constexpr uint64_t addr = 0x500;

    auto write_data = make_pattern(data_size, [](size_t i) { return i % 256; });

    tt_device->write_data(write_data.data(), core, addr, data_size);

    std::vector<uint8_t> tlb_read(data_size, 0);
    tt_device->read_data(tlb_read.data(), core, addr, data_size);

    std::vector<uint8_t> direct_read(data_size, 0);
    tile_read(core, addr, direct_read.data(), data_size);

    EXPECT_EQ(write_data, tlb_read) << "read_from_device disagrees with write_to_device";
    EXPECT_EQ(write_data, direct_read) << "tile_rd_bytes disagrees with write_to_device";
}

// Write via tile_wr_bytes; both read_data and tile_rd_bytes must return the same data.
TEST_F(TTSimDeviceIOFixture, TileWrBytesBothReadsConsistent) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 256;
    constexpr uint64_t addr = 0x600;

    auto write_data = make_pattern(data_size, [](size_t i) { return (i * 5 + 13) % 256; });

    tile_write(core, addr, write_data.data(), data_size);

    std::vector<uint8_t> tlb_read(data_size, 0);
    tt_device->read_data(tlb_read.data(), core, addr, data_size);

    std::vector<uint8_t> direct_read(data_size, 0);
    tile_read(core, addr, direct_read.data(), data_size);

    EXPECT_EQ(write_data, tlb_read) << "read_from_device disagrees with tile_wr_bytes";
    EXPECT_EQ(write_data, direct_read) << "tile_rd_bytes disagrees with tile_wr_bytes";
}

// ---------------------------------------------------------------------------
// Multiple cores
// ---------------------------------------------------------------------------

// Write to the first N TENSIX cores alternating between the two write APIs;
// verify that both read APIs agree with what was written on every core.
TEST_F(TTSimDeviceIOFixture, MultiCoreAlternatingAPIsConsistent) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);

    const size_t num_cores = std::min(tensix_cores.size(), size_t(4));
    constexpr size_t data_size = 128;
    constexpr uint64_t addr = 0x700;

    for (size_t i = 0; i < num_cores; i++) {
        const tt_xy_pair core = soc.translate_coord_to(tensix_cores[i], CoordSystem::TRANSLATED).to_pair();

        auto write_data = make_pattern(data_size, [i](size_t j) { return (i * 50 + j) % 256; });

        // Alternate write APIs across cores.
        if (i % 2 == 0) {
            tt_device->write_data(write_data.data(), core, addr, data_size);
        } else {
            tile_write(core, addr, write_data.data(), data_size);
        }

        std::vector<uint8_t> tlb_read(data_size, 0);
        tt_device->read_data(tlb_read.data(), core, addr, data_size);

        std::vector<uint8_t> direct_read(data_size, 0);
        tile_read(core, addr, direct_read.data(), data_size);

        EXPECT_EQ(write_data, tlb_read) << "read_from_device mismatch on core index " << i;
        EXPECT_EQ(write_data, direct_read) << "tile_rd_bytes mismatch on core index " << i;
    }
}

// Write distinct data to multiple cores via write_data, read back via
// tile_rd_bytes; confirm no data bleed between cores.
TEST_F(TTSimDeviceIOFixture, MultiCoreWriteToDeviceReadByTileRdBytesNoBleed) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);

    const size_t num_cores = std::min(tensix_cores.size(), size_t(4));
    constexpr size_t data_size = 64;
    constexpr uint64_t addr = 0x800;

    // Write distinct patterns to each core.
    std::vector<std::vector<uint8_t>> all_patterns(num_cores);
    for (size_t i = 0; i < num_cores; i++) {
        const tt_xy_pair core = soc.translate_coord_to(tensix_cores[i], CoordSystem::TRANSLATED).to_pair();
        all_patterns[i] = make_pattern(data_size, [i](size_t j) { return (i * 31 + j) % 256; });
        tt_device->write_data(all_patterns[i].data(), core, addr, data_size);
    }

    // Read back and verify each core still holds its own pattern.
    for (size_t i = 0; i < num_cores; i++) {
        const tt_xy_pair core = soc.translate_coord_to(tensix_cores[i], CoordSystem::TRANSLATED).to_pair();
        std::vector<uint8_t> read_data(data_size, 0);
        tile_read(core, addr, read_data.data(), data_size);
        EXPECT_EQ(all_patterns[i], read_data) << "Data bleed detected on core index " << i;
    }
}

// Write distinct data to multiple cores via tile_wr_bytes, read back via
// read_data; confirm no data bleed between cores.
TEST_F(TTSimDeviceIOFixture, MultiCoreTileWrBytesReadByReadFromDeviceNoBleed) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);

    const size_t num_cores = std::min(tensix_cores.size(), size_t(4));
    constexpr size_t data_size = 64;
    constexpr uint64_t addr = 0x900;

    // Write distinct patterns to each core.
    std::vector<std::vector<uint8_t>> all_patterns(num_cores);
    for (size_t i = 0; i < num_cores; i++) {
        const tt_xy_pair core = soc.translate_coord_to(tensix_cores[i], CoordSystem::TRANSLATED).to_pair();
        all_patterns[i] = make_pattern(data_size, [i](size_t j) { return (i * 41 + j * 3) % 256; });
        tile_write(core, addr, all_patterns[i].data(), data_size);
    }

    // Read back and verify each core still holds its own pattern.
    for (size_t i = 0; i < num_cores; i++) {
        const tt_xy_pair core = soc.translate_coord_to(tensix_cores[i], CoordSystem::TRANSLATED).to_pair();
        std::vector<uint8_t> read_data(data_size, 0);
        tt_device->read_data(read_data.data(), core, addr, data_size);
        EXPECT_EQ(all_patterns[i], read_data) << "Data bleed detected on core index " << i;
    }
}

// ---------------------------------------------------------------------------
// Repeated write/read cycles (mirrors DynamicTLB_RW style)
// ---------------------------------------------------------------------------

// Repeatedly write a pattern then zeros via alternating APIs across several
// address offsets, confirming both read APIs agree at each step.
TEST_F(TTSimDeviceIOFixture, RepeatedWriteReadCycles) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t data_size = 40;
    constexpr uint32_t num_loops = 10;

    auto pattern = make_pattern(data_size, [](size_t i) { return i % 256; });
    std::vector<uint8_t> zeros(data_size, 0);

    uint64_t addr = 0x100;
    for (uint32_t loop = 0; loop < num_loops; loop++, addr += 0x40) {
        // Write pattern via TLB.
        tt_device->write_data(pattern.data(), core, addr, data_size);

        std::vector<uint8_t> tlb_read(data_size, 0);
        tt_device->read_data(tlb_read.data(), core, addr, data_size);
        EXPECT_EQ(pattern, tlb_read) << "TLB read mismatch at loop " << loop;

        std::vector<uint8_t> direct_read(data_size, 0);
        tile_read(core, addr, direct_read.data(), data_size);
        EXPECT_EQ(pattern, direct_read) << "Direct read mismatch at loop " << loop;

        // Zero out via tile_wr_bytes.
        tile_write(core, addr, zeros.data(), data_size);

        std::vector<uint8_t> tlb_read_zeros(data_size, 0xFF);
        tt_device->read_data(tlb_read_zeros.data(), core, addr, data_size);
        EXPECT_EQ(zeros, tlb_read_zeros) << "TLB read of zeros mismatch at loop " << loop;

        std::vector<uint8_t> direct_read_zeros(data_size, 0xFF);
        tile_read(core, addr, direct_read_zeros.data(), data_size);
        EXPECT_EQ(zeros, direct_read_zeros) << "Direct read of zeros mismatch at loop " << loop;
    }
}

// ---------------------------------------------------------------------------
// 4GB TLB (BAR4) path — Blackhole only
// ---------------------------------------------------------------------------

// Allocate a 4GB TLB window explicitly. On Blackhole this is mapped through BAR4
// rather than BAR0, exercising SimulationTlbAllocator::get_tlb_address_from_index's
// BAR4 branch and the simulator's BAR4 TLB-translation path.
TEST_F(TTSimTlbWindowFixture, FourGBTlbBar4PathRoundTrip) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    if (soc.get_arch() != tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "4GB TLBs only exist on Blackhole; skipping for arch " << tt::arch_to_str(soc.get_arch());
    }

    auto tensix_cores = soc.get_cores(CoreType::TENSIX);
    const tt_xy_pair core = soc.translate_coord_to(tensix_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t SIZE_4GB = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    std::unique_ptr<IoWindow> tlb_window = tt_device->create_io_window(
        {.core_start = core, .addr = 0}, {.mapping = HostMemoryCaching::WC, .size = SIZE_4GB});
    ASSERT_NE(tlb_window, nullptr) << "Failed to allocate a 4GB TLB window on Blackhole";
    EXPECT_EQ(tlb_window->get_size(), SIZE_4GB);

    constexpr size_t data_size = 1024;
    constexpr uint64_t addr = 0x1000;
    auto write_data = make_pattern(data_size, [](size_t i) { return (i * 7 + 11) % 256; });

    // Write through the 4GB window (hits BAR4), read back through both the same 4GB window and
    // read_data — all three views must agree. read_data goes through the cached 2MB
    // BAR0 window on Blackhole, so it is a genuinely different route to the same memory.
    write_block_reconfigure(*tlb_window, write_data.data(), core, addr, data_size, NocId::NOC0);

    std::vector<uint8_t> tlb_read(data_size, 0);
    read_block_reconfigure(*tlb_window, tlb_read.data(), core, addr, data_size, NocId::NOC0);
    EXPECT_EQ(write_data, tlb_read) << "4GB-TLB read disagrees with 4GB-TLB write";

    std::vector<uint8_t> bar0_read(data_size, 0);
    tt_device->read_data(bar0_read.data(), core, addr, data_size, NocId::NOC0);
    EXPECT_EQ(write_data, bar0_read) << "BAR0-window read disagrees with 4GB-TLB write";
}

// Same BAR4 path, but targeting a DRAM tile. The 4GB TLB resolves to a NOC (x,y) address
// independent of tile type, so this confirms the BAR4 route reaches DRAM as well as Tensix.
TEST_F(TTSimTlbWindowFixture, FourGBTlbBar4PathDramRoundTrip) {
    const SocDescriptor& soc = tt_device->get_soc_descriptor();
    if (soc.get_arch() != tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "4GB TLBs only exist on Blackhole; skipping for arch " << tt::arch_to_str(soc.get_arch());
    }

    auto dram_cores = soc.get_cores(CoreType::DRAM);
    ASSERT_FALSE(dram_cores.empty()) << "No DRAM cores in SOC descriptor";
    const tt_xy_pair core = soc.translate_coord_to(dram_cores.at(0), CoordSystem::TRANSLATED).to_pair();

    constexpr size_t SIZE_4GB = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    std::unique_ptr<IoWindow> tlb_window = tt_device->create_io_window(
        {.core_start = core, .addr = 0}, {.mapping = HostMemoryCaching::WC, .size = SIZE_4GB});
    ASSERT_NE(tlb_window, nullptr) << "Failed to allocate a 4GB TLB window on Blackhole";
    EXPECT_EQ(tlb_window->get_size(), SIZE_4GB);

    constexpr size_t data_size = 1024;
    constexpr uint64_t addr = 0x1000;
    auto write_data = make_pattern(data_size, [](size_t i) { return (i * 13 + 5) % 256; });

    write_block_reconfigure(*tlb_window, write_data.data(), core, addr, data_size, NocId::NOC0);

    std::vector<uint8_t> tlb_read(data_size, 0);
    read_block_reconfigure(*tlb_window, tlb_read.data(), core, addr, data_size, NocId::NOC0);
    EXPECT_EQ(write_data, tlb_read) << "4GB-TLB read disagrees with 4GB-TLB write to DRAM";

    std::vector<uint8_t> bar0_read(data_size, 0);
    tt_device->read_data(bar0_read.data(), core, addr, data_size, NocId::NOC0);
    EXPECT_EQ(write_data, bar0_read) << "BAR0-window read disagrees with 4GB-TLB write to DRAM";
}

}  // namespace tt::umd
