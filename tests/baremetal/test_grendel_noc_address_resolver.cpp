// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <stdexcept>

#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/coordinates/grendel_noc_address_resolver.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"

using namespace tt;
using namespace tt::umd;

// Golden vectors below are taken verbatim from the generated qsr.s1 address map in the
// grendelemulation repo (models/qsr.s1/att/address_map.csv), which is emitted by the same firmware
// generator that programs the ATT. Its noc_x/noc_y columns are package coordinates, which is also
// the frame the resolver takes and the frame the soc descriptor in tt-umd-simulators declares
// (emu/qsr-s1-t6x1_DM/qsr-s1-t6x1_DM_emu.yaml) -- so these cases need no conversion.
//
// They exist to fail loudly if UMD's window table ever drifts from the firmware's golden map -- a
// drift there silently targets the wrong tile rather than erroring.

namespace {

// Defaults describe the qsr.s1 chiplet family: origin (1,1), 10x6 mesh, NEO grid (2,2)-(9,5).
GrendelAddressWindows qsr_s1_windows() { return GrendelAddressWindows{}; }

}  // namespace

TEST(GrendelNocAddressResolver, DefaultWindowTableIsSelfConsistent) { EXPECT_NO_THROW(qsr_s1_windows().validate()); }

// address_map.csv, space=TensixNeo: (noc_x, noc_y) -> start_address.
TEST(GrendelNocAddressResolver, TensixL1MatchesGoldenAddressMap) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    // tile_id 0 -- first NEO tile, and the only populated one in t6x1.
    EXPECT_EQ(windows.tensix_l1_address(2, 2, 0), 0x10000000000ULL);
    // tile_id 1 -- next column
    EXPECT_EQ(windows.tensix_l1_address(3, 2, 0), 0x10001000000ULL);
    // tile_id 8 -- next row, so the index advances by the 8-wide NEO grid
    EXPECT_EQ(windows.tensix_l1_address(2, 3, 0), 0x10008000000ULL);
    // tile_id 31 -- last NEO tile
    EXPECT_EQ(windows.tensix_l1_address(9, 5, 0), 0x1001f000000ULL);
}

// address_map.csv, space=Config chiplet=Quasar[0]: tile_id counts row-major from the mesh origin.
TEST(GrendelNocAddressResolver, ConfigApertureMatchesGoldenAddressMap) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    // tile_id 0 -- the SMU, which is also the mesh origin
    EXPECT_EQ(windows.config_address(1, 1, 0), 0x1800000000ULL);
    // tile_id 10 -- one full mesh row on
    EXPECT_EQ(windows.config_address(1, 2, 0), 0x18a0000000ULL);
    // tile_id 21
    EXPECT_EQ(windows.config_address(2, 3, 0), 0x1950000000ULL);
    // tile_id 59 -- last mesh tile
    EXPECT_EQ(windows.config_address(10, 6, 0), 0x1bb0000000ULL);
}

TEST(GrendelNocAddressResolver, DramWindowIsIndexedByChannel) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    EXPECT_EQ(windows.dram_address(0, 0), 0x1000000000000ULL);
    // 8 GiB per DRAM chiplet.
    EXPECT_EQ(windows.dram_address(1, 0), 0x1000200000000ULL);
    EXPECT_EQ(windows.dram_address(3, 0), 0x1000600000000ULL);
}

// CCE register offsets are relative to one CCE. The channel selects the DRAM chiplet and the location
// selects the CCE. The same number as a GDDR offset stays in the DRAM window.
TEST(GrendelNocAddressResolver, DramCceControlOffsetIsRelativeToOneCce) {
    GrendelAddressWindows windows = qsr_s1_windows();
    windows.dram_chiplet_config_base = 0;
    windows.dram_chiplet_config_stride = 0x8000000ULL;

    EXPECT_EQ(windows.dram_cce_control_address(0, 0, 0x02000000), 0x02000000ULL);
    EXPECT_EQ(windows.dram_cce_control_address(0, 1, 0x02000000), 0x03000000ULL);
    EXPECT_EQ(windows.dram_cce_control_address(0, 1, 0x02200000), 0x03200000ULL);
    EXPECT_EQ(windows.dram_cce_control_address(1, 0, 0x02200000), 0x0A200000ULL);
    EXPECT_EQ(windows.dram_cce_control_address(1, 1, 0x02000000), 0x0B000000ULL);

    EXPECT_EQ(windows.dram_address(0, 0x02000000), windows.dram_base + 0x02000000ULL);
    EXPECT_NE(windows.dram_address(0, 0x02000000), windows.dram_cce_control_address(0, 0, 0x02000000));

    EXPECT_THROW(windows.dram_cce_control_address(0, 8, 0x02000000), std::exception);
}

// address_map.csv, space=CCE. The host offset is the ATT base of CCE0; the CCE index selects the slot.
TEST(GrendelNocAddressResolver, PackageDramCceSramMatchesGoldenAddressMap) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    EXPECT_EQ(windows.dram_l1_noc_offset, 0x1280000000ULL);
    EXPECT_EQ(windows.dram_l1_address(0, windows.dram_l1_noc_offset), 0x1280000000ULL);
    EXPECT_EQ(windows.dram_l1_address(1, windows.dram_l1_noc_offset), 0x1280400000ULL);
    EXPECT_EQ(windows.dram_l1_address(2, windows.dram_l1_noc_offset), 0x1280800000ULL);
    EXPECT_EQ(windows.dram_l1_address(3, windows.dram_l1_noc_offset), 0x1280c00000ULL);
    EXPECT_TRUE(windows.is_dram_l1_address(0x1280000800ULL));
    EXPECT_FALSE(windows.is_dram_l1_address(0x2000000800ULL));
}

// address_map.csv, Config space of the DRAM chiplet, lane 0. CCE registers are local offsets inside that
// 128 MiB aperture.
TEST(GrendelNocAddressResolver, PackageDramChipletConfigCarriesCceControl) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    EXPECT_EQ(windows.dram_cce_control_address(0, 0, 0x02000000), 0x1302000000ULL);
    EXPECT_EQ(windows.dram_cce_control_address(0, 1, 0x02000000), 0x1303000000ULL);
    EXPECT_EQ(windows.dram_cce_control_address(1, 0, 0x02200000), 0x130A200000ULL);
}

TEST(GrendelNocAddressResolver, DramCoreL1TagSelectsPerChannelSram) {
    GrendelAddressWindows windows = qsr_s1_windows();
    windows.dram_l1_noc_offset = 0x2000000000ULL;
    windows.dram_l1_base = 0x40000000ULL;
    windows.dram_l1_stride = 0x400000ULL;
    windows.dram_l1_size = 0x400000ULL;
    ASSERT_NO_THROW(windows.validate());

    EXPECT_FALSE(windows.is_dram_l1_address(0x800));
    EXPECT_TRUE(windows.is_dram_l1_address(0x2000000800ULL));
    EXPECT_EQ(windows.dram_l1_address(0, 0x2000000800ULL), 0x40000800ULL);
    EXPECT_EQ(windows.dram_l1_address(1, 0x2000000800ULL), 0x40400800ULL);
}

TEST(GrendelNocAddressResolver, OffsetIsAddedWithinTheWindowGranule) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    EXPECT_EQ(windows.tensix_l1_address(2, 2, 0x1234), 0x10000001234ULL);
    EXPECT_EQ(windows.config_address(1, 1, 0x2010000), 0x1802010000ULL);
    EXPECT_EQ(windows.dram_address(1, 0x40), 0x1000200000040ULL);

    // Largest offset that still lands in the same slot.
    EXPECT_EQ(windows.tensix_l1_address(2, 2, windows.neo_l1_stride - 1), 0x10000ffffffULL);
}

// An offset at or beyond the stride would carry into the next slot and hit a different core. That
// is the silent-misrouting failure this component exists to prevent, so it must throw.
TEST(GrendelNocAddressResolver, OffsetBeyondWindowGranuleThrows) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    EXPECT_THROW(windows.tensix_l1_address(2, 2, windows.neo_l1_stride), std::exception);
    EXPECT_THROW(windows.config_address(1, 1, windows.config_stride), std::exception);
    EXPECT_THROW(windows.dram_address(0, windows.dram_stride), std::exception);
}

TEST(GrendelNocAddressResolver, NeoGridBoundsAreHalfOpen) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    EXPECT_TRUE(windows.is_in_neo_grid(2, 2));
    EXPECT_TRUE(windows.is_in_neo_grid(9, 5));
    // The SMU and the mesh edge rings are not NEO tiles.
    EXPECT_FALSE(windows.is_in_neo_grid(1, 1));
    EXPECT_FALSE(windows.is_in_neo_grid(10, 5));
    EXPECT_FALSE(windows.is_in_neo_grid(9, 6));

    EXPECT_THROW(windows.tensix_l1_address(1, 1, 0), std::exception);
}

// Cores the soc descriptor declares outside the Quasar mesh -- the Peripheral I/O chiplet column at package x=11
// and the DRAM chiplet D2D ingress rows at package y=0 / y=7 -- have no config slot, and must not silently
// alias onto a Quasar tile.
TEST(GrendelNocAddressResolver, CoreOutsideMeshHasNoConfigAperture) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    EXPECT_TRUE(windows.is_in_mesh(1, 1));
    EXPECT_TRUE(windows.is_in_mesh(10, 6));

    // Peripheral I/O chiplet tiles, listed as router_only in the descriptor at x=11.
    EXPECT_FALSE(windows.is_in_mesh(11, 2));
    EXPECT_THROW(windows.config_address(11, 2, 0), std::exception);

    // North and south DRAM chiplet D2D ingress rows.
    EXPECT_FALSE(windows.is_in_mesh(4, 7));
    EXPECT_THROW(windows.config_address(4, 7, 0), std::exception);
    EXPECT_FALSE(windows.is_in_mesh(7, 0));
    EXPECT_THROW(windows.config_address(7, 0, 0), std::exception);
}

// stride == 1 << ep_idx is an ATT invariant, not a convention: the hardware recovers the window
// index by slicing address bits, so a non-power-of-two stride cannot be expressed at all.
TEST(GrendelNocAddressResolver, NonPowerOfTwoStrideIsRejected) {
    GrendelAddressWindows windows = qsr_s1_windows();
    windows.config_stride = 0x30000000;
    EXPECT_THROW(windows.validate(), std::exception);

    windows = qsr_s1_windows();
    windows.neo_l1_stride = 0;
    EXPECT_THROW(windows.validate(), std::exception);
}

TEST(GrendelNocAddressResolver, EmptyGridIsRejected) {
    GrendelAddressWindows windows = qsr_s1_windows();
    windows.mesh_x_size = 0;
    EXPECT_THROW(windows.validate(), std::exception);

    windows = qsr_s1_windows();
    windows.neo_x_count = 0;
    EXPECT_THROW(windows.validate(), std::exception);
}

// Regression guard for the frame bug this component replaces. py/umd/remote.py keyed its DRAM
// lookup on package-frame ingress coordinates while addressing NEO/config in the physical frame
// (package minus the origin). Mixing them makes package (8,1) -- a real bottom-row mesh tile --
// arrive as physical (7,0), which collides with the south DRAM chiplet ingress coordinate (7,0) and
// misroutes a config access into DRAM chiplet m2's GDDR window.
//
// In a single package frame the two rows cannot collide: the south ingress row is y=0 and the
// bottom mesh row is y=1, so they are simply different coordinates.
TEST(GrendelNocAddressResolver, MeshAndDramIngressRowsDoNotCollideInPackageFrame) {
    const GrendelAddressWindows windows = qsr_s1_windows();

    // The real bottom-row mesh tile resolves to its own config slot (tile_id 7).
    EXPECT_TRUE(windows.is_in_mesh(8, 1));
    const uint64_t config = windows.config_address(8, 1, 0);
    EXPECT_EQ(config, windows.config_base + 7 * windows.config_stride);
    EXPECT_LT(config, windows.dram_base);

    // The south ingress coordinate is a distinct point that is not a mesh tile at all.
    EXPECT_FALSE(windows.is_in_mesh(7, 0));
}

TEST(GrendelNocAddressResolver, DramCceDmriscRemapUsesPackageWindows) {
    const auto first = dram_cce_dmrisc_remap_entries(GrendelAddressWindows{}, 0);
    EXPECT_EQ(first[0].region_start, 0x1300000000ULL);
    EXPECT_EQ(first[0].region_end, 0x1300000000ULL + 0x8000000ULL);
    EXPECT_EQ(first[0].local_base, 0u);
    EXPECT_EQ(first[1].region_start, 0x1280000000ULL);
    EXPECT_EQ(first[1].region_end, 0x1280000000ULL + 0x800000ULL);
    EXPECT_EQ(first[1].local_base, 0x40000000ULL);
    EXPECT_EQ(first[2].region_start, 0x1000000000000ULL);
    EXPECT_EQ(first[2].region_end, 0x1000000000000ULL + 0x200000000ULL);
    EXPECT_EQ(first[2].local_base, 0x800000000ULL);

    const auto second = dram_cce_dmrisc_remap_entries(GrendelAddressWindows{}, 1);
    EXPECT_EQ(second[0].region_start, 0x1308000000ULL);
    EXPECT_EQ(second[1].region_start, 0x1280800000ULL);
    EXPECT_EQ(second[2].region_start, 0x1000200000000ULL);
}

// mmk.yaml records one core per CCE of HSIO tiles 0-3: column 4 is CCE0 and column 5 is CCE1. Tile 0 TL1 is
// 0x22800000, tiles are 0x4000000 apart, and CCE1 SRAM follows CCE0's 4 MiB. HSIO 2 CCE 0 SRAM is 0x2A800000.
// Control is the HSIO tile base 0x20000000, not that SRAM window, and CCE1's is 16 MiB above it.
TEST(GrendelNocAddressResolver, EtherChipletSramAndControlFollowTheHsioTile) {
    const SocDescriptor package(std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mmk.yaml")));
    const GrendelNocAddressResolver resolver(package, chiplet_local_address_windows(package));
    const std::vector<CoreCoord> eth = package.get_cores(CoreType::ETH);
    ASSERT_EQ(eth.size(), 8u);
    const auto core_at = [&eth](uint32_t x, uint32_t y) {
        const auto it = std::find_if(eth.begin(), eth.end(), [&](const CoreCoord& c) { return c.x == x && c.y == y; });
        EXPECT_NE(it, eth.end());
        return it != eth.end() ? *it : eth.front();
    };
    const CoreCoord hsio0_eth_cce0 = core_at(4, 0);
    const CoreCoord hsio2_eth_cce0 = core_at(4, 2);
    const CoreCoord hsio3_eth_cce0 = core_at(4, 3);
    const CoreCoord hsio2_eth_cce1 = core_at(5, 2);

    constexpr uint64_t kOffset = 0x800;
    EXPECT_EQ(resolver.eth_cce_sram_address(hsio0_eth_cce0, kOffset), 0x22800000ULL + kOffset);
    EXPECT_EQ(resolver.eth_cce_sram_address(hsio2_eth_cce0, kOffset), 0x2A800000ULL + kOffset);
    EXPECT_EQ(resolver.eth_cce_sram_address(hsio3_eth_cce0, kOffset), 0x2E800000ULL + kOffset);
    EXPECT_EQ(resolver.to_flat_address(hsio2_eth_cce0, kOffset, NocId::NOC0), 0x2A800000ULL + kOffset);
    EXPECT_EQ(resolver.eth_cce_control_address(hsio0_eth_cce0, 0), 0x20000000ULL);
    EXPECT_EQ(resolver.eth_cce_control_address(hsio2_eth_cce0, 0), 0x28000000ULL);
    EXPECT_EQ(resolver.eth_cce_control_address(hsio2_eth_cce0, grendel::ETH_CCE_PF_CTRL_RESET_OFFSET), 0x28200000ULL);
    EXPECT_EQ(resolver.eth_cce_control_address(hsio3_eth_cce0, grendel::ETH_CCE_PF_CTRL_RESET_OFFSET), 0x2C200000ULL);
    EXPECT_EQ(resolver.eth_cce_sram_address(hsio2_eth_cce1, kOffset), 0x2AC00000ULL + kOffset);
    EXPECT_EQ(resolver.eth_cce_control_address(hsio2_eth_cce1, 0), 0x29000000ULL);
    EXPECT_EQ(resolver.eth_cce_control_address(hsio2_eth_cce1, grendel::ETH_CCE_PF_CTRL_RESET_OFFSET), 0x29200000ULL);

    // Columns 4 and 5 are outside the DRAM chiplet mesh. They must not pick up a config slot.
    EXPECT_THROW(resolver.get_windows().config_address(static_cast<uint32_t>(hsio0_eth_cce0.x), static_cast<uint32_t>(hsio0_eth_cce0.y), 0), std::exception);

    // DRAM chiplet CCE0 on channel 0 is still the chiplet-local SRAM base.
    const CoreCoord package_dram_cce = package.get_dram_core_for_channel(0, 0, CoordSystem::NOC0);
    const uint64_t package_dram_cce_sram =
        resolver.to_flat_address(package_dram_cce, resolver.get_windows().dram_l1_noc_offset, NocId::NOC0);
    EXPECT_EQ(package_dram_cce_sram, 0x40000000ULL);
    EXPECT_THROW(resolver.eth_cce_sram_address(package_dram_cce, 0), std::exception);

    const SocDescriptor dram_chiplet(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mimir_2x_package.yaml")));
    const GrendelNocAddressResolver dram_chiplet_resolver(dram_chiplet, chiplet_local_address_windows(dram_chiplet));
    const CoreCoord dram_cce = dram_chiplet.get_dram_core_for_channel(0, 0, CoordSystem::NOC0);
    EXPECT_EQ(
        dram_chiplet_resolver.to_flat_address(
            dram_cce, dram_chiplet_resolver.get_windows().dram_l1_noc_offset, NocId::NOC0),
        0x40000000ULL);
    EXPECT_THROW(dram_chiplet_resolver.eth_cce_sram_address(dram_cce, 0), std::exception);
}
