// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/package_layout.hpp"

using namespace tt::umd;

// Expected values are written out from the registry's specification rather than read from the
// registry, so a transcription error fails here.

namespace {

struct ExpectedBus {
    ChipletKind chiplet;
    uint32_t instance;
    std::string emu_axi_id;
};

struct ExpectedLink {
    uint32_t dram_chiplet_instance;
    uint32_t d2d;
    ChipletKind peer;
    uint32_t peer_instance;
    uint32_t peer_d2d;
};

void expect_entry(
    const std::string& name,
    const std::vector<ExpectedBus>& buses,
    uint32_t rows_per_hsio,
    const std::vector<ExpectedLink>& links) {
    SCOPED_TRACE(name);
    const att::PackageMaps& package = att::find_package_maps(name);
    EXPECT_EQ(std::string(package.name), name);
    EXPECT_EQ(package.chiplet_local, &att::GRENDEL_CHIPLET_LOCAL_MAP);

    ASSERT_EQ(package.buses.size(), buses.size());
    for (uint32_t i = 0; i < buses.size(); ++i) {
        EXPECT_EQ(package.buses[i].chiplet, buses[i].chiplet) << "bus " << i;
        EXPECT_EQ(package.buses[i].instance, buses[i].instance) << "bus " << i;
        EXPECT_EQ(std::string(package.buses[i].emu_axi_id), buses[i].emu_axi_id) << "bus " << i;
    }

    // The same four ranges in every entry.
    const std::vector<att::DecodeRange> decode = {
        {0x0, 0x1000'0000, ChipletKind::DRAM, 27, 1, 0x0, 0x7FF'FFFF},
        {0x2000'0000, 0x2000'0000, ChipletKind::ETHERNET, 0, 0, 0x2000'0000, 0x1FFF'FFFF},
        {0x4000'0000, 0x100'0000, ChipletKind::DRAM, 23, 1, 0x4000'0000, 0x7F'FFFF},
        {0x8'0000'0000, 0x8'0000'0000, ChipletKind::DRAM, 34, 1, 0x8'0000'0000, 0x1'FFFF'FFFF},
    };
    ASSERT_EQ(package.decode.size(), decode.size());
    for (uint32_t i = 0; i < decode.size(); ++i) {
        const att::DecodeRange& range = package.decode[i];
        EXPECT_EQ(range.flat_base, decode[i].flat_base) << "range " << i;
        EXPECT_EQ(range.flat_size, decode[i].flat_size) << "range " << i;
        EXPECT_EQ(range.chiplet, decode[i].chiplet) << "range " << i;
        EXPECT_EQ(range.instance_shift, decode[i].instance_shift) << "range " << i;
        EXPECT_EQ(range.instance_mask, decode[i].instance_mask) << "range " << i;
        EXPECT_EQ(range.local_base, decode[i].local_base) << "range " << i;
        EXPECT_EQ(range.local_mask, decode[i].local_mask) << "range " << i;
    }

    EXPECT_EQ(package.dram_cce_rows_per_dram_chiplet, 2u);
    EXPECT_EQ(package.eth_cce_rows_per_hsio, rows_per_hsio);

    ASSERT_EQ(package.d2d_links.size(), links.size());
    for (uint32_t i = 0; i < links.size(); ++i) {
        const att::PackageD2dLink& link = package.d2d_links[i];
        EXPECT_EQ(link.dram_chiplet_instance, links[i].dram_chiplet_instance) << "link " << i;
        EXPECT_EQ(link.d2d, links[i].d2d) << "link " << i;
        EXPECT_EQ(link.peer, links[i].peer) << "link " << i;
        EXPECT_EQ(link.peer_instance, links[i].peer_instance) << "link " << i;
        EXPECT_EQ(link.peer_d2d, links[i].peer_d2d) << "link " << i;
    }
}

void expect_decode(uint64_t flat, ChipletKind chiplet, uint32_t instance, uint64_t local_address) {
    for (const char* name : {"mimir_1x1", "mimir_2x", "mmk"}) {
        const att::ChipletAddress address = att::decode_flat_address(att::find_package_maps(name), flat);
        EXPECT_EQ(address.chiplet, chiplet) << name << " " << std::hex << flat;
        EXPECT_EQ(address.instance, instance) << name << " " << std::hex << flat;
        EXPECT_EQ(address.local_address, local_address) << name << " " << std::hex << flat;
    }
}

void expect_no_decode(uint64_t flat) {
    for (const char* name : {"mimir_1x1", "mimir_2x", "mmk"}) {
        try {
            att::decode_flat_address(att::find_package_maps(name), flat);
            ADD_FAILURE() << "Expected a RuntimeError for " << std::hex << flat << " in " << name;
        } catch (const std::runtime_error& error) {
            char printed[32];
            std::snprintf(printed, sizeof(printed), "%#llx", static_cast<unsigned long long>(flat));
            EXPECT_NE(std::string(error.what()).find(printed), std::string::npos) << error.what();
        }
    }
}

}  // namespace

TEST(GrendelPackages, Mimir1x1HasOneDramChipletBusAndNoLinks) {
    expect_entry("mimir_1x1", {{ChipletKind::DRAM, 0, "m0"}}, 0, {});
}

TEST(GrendelPackages, Mimir2xLinksItsDramChipletsD2d1ToD2d0) {
    expect_entry(
        "mimir_2x",
        {{ChipletKind::DRAM, 0, "m0"}, {ChipletKind::DRAM, 1, "m1"}},
        0,
        {{0, 1, ChipletKind::DRAM, 1, 0}, {1, 0, ChipletKind::DRAM, 0, 1}});
}

TEST(GrendelPackages, MmkAddsEthernetChipletOnDramChiplet1D2d1) {
    expect_entry(
        "mmk",
        {{ChipletKind::DRAM, 0, "m0"}, {ChipletKind::DRAM, 1, "m1"}, {ChipletKind::ETHERNET, 0, "k0"}},
        4,
        {{0, 1, ChipletKind::DRAM, 1, 0}, {1, 0, ChipletKind::DRAM, 0, 1}, {1, 1, ChipletKind::ETHERNET, 0, 2}});
}

TEST(GrendelPackages, UnknownNameListsTheKnownNames) {
    try {
        att::find_package_maps("mimir_3x");
        FAIL() << "Expected a RuntimeError";
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        for (const char* name : {"mimir_3x", "mimir_1x1", "mimir_2x", "mmk"}) {
            EXPECT_NE(message.find(name), std::string::npos) << message;
        }
    }
}

TEST(GrendelPackages, DecodeFlatAddressFollowsTheDecodeRanges) {
    // DRAM chiplet config apertures: DRAM chiplet addr >> 27, local addr & 0x7FF'FFFF (DRAM chiplet 1 CCE 1 control
    // view).
    expect_decode(0x0B00'0010, ChipletKind::DRAM, 1, 0x0300'0010);
    // Ethernet chiplet: the address itself (HSIO tile 2 CCE 1 SRAM).
    expect_decode(0x2AC0'0100, ChipletKind::ETHERNET, 0, 0x2AC0'0100);
    // DRAM chiplet CCE SRAM: DRAM chiplet (addr - 0x4000'0000) >> 23, local 0x4000'0000 + (addr & 0x7F'FFFF).
    expect_decode(0x4080'1000, ChipletKind::DRAM, 1, 0x4000'1000);
    // DRAM chiplet GDDR: DRAM chiplet (addr >> 34) & 1, local 0x8'0000'0000 + (addr & 0x1'FFFF'FFFF).
    expect_decode(0xF'0000'0020, ChipletKind::DRAM, 1, 0x9'0000'0020);
    // The first address of each range.
    expect_decode(0x0, ChipletKind::DRAM, 0, 0x0);
    expect_decode(0x2000'0000, ChipletKind::ETHERNET, 0, 0x2000'0000);
    expect_decode(0x4000'0000, ChipletKind::DRAM, 0, 0x4000'0000);
    expect_decode(0x8'0000'0000, ChipletKind::DRAM, 0, 0x8'0000'0000);
    // The last address of each range.
    expect_decode(0xFFF'FFFF, ChipletKind::DRAM, 1, 0x7FF'FFFF);
    expect_decode(0x3FFF'FFFF, ChipletKind::ETHERNET, 0, 0x3FFF'FFFF);
    expect_decode(0x40FF'FFFF, ChipletKind::DRAM, 1, 0x407F'FFFF);
    expect_decode(0xF'FFFF'FFFF, ChipletKind::DRAM, 1, 0x9'FFFF'FFFF);
    // The GDDR slots of both DRAM handles of DRAM chiplet 0, (0, 0) and (1, 0), reach the same bytes.
    expect_decode(0x8'0000'0020, ChipletKind::DRAM, 0, 0x8'0000'0020);
    expect_decode(0xA'0000'0020, ChipletKind::DRAM, 0, 0x8'0000'0020);
}

TEST(GrendelPackages, DecodeFlatAddressOutsideEveryRangeThrows) {
    expect_no_decode(0x1000'0000);
    expect_no_decode(0x1FFF'FFFC);
    expect_no_decode(0x4100'0000);
    expect_no_decode(0x7'FFFF'FFFC);
    expect_no_decode(0x10'0000'0000);
}
