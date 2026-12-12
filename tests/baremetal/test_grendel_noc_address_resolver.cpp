// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>

#include "coordinates/att/spa_address.hpp"
#include "tt-umd/coordinates/att/att_map.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/att_window.hpp"
#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/reset/cce_control.hpp"

using namespace tt;
using namespace tt::umd;

// Expected values are written out from the chiplet tables' specification rather than read from the
// map, so a transcription error in the map fails here. Handles: Mimir i CCE c is DRAM core
// (2i + c, 0), Mimir i's SMC is (i, 1), Keraunos HSIO tile h CCE c is eth core (4 + c, h).

namespace {

constexpr uint64_t MiB = uint64_t{1} << 20;
constexpr uint64_t GiB = uint64_t{1} << 30;

// Core-local ranges both tables declare.
constexpr uint64_t DRAM_CCE_L1_BASE = 0x20'0000'0000;
constexpr uint64_t CCE_CTRL_BASE = 0x21'0000'0000;

constexpr uint64_t PF_CTRL_RESET = 0x20'0000;

// Message parts that tell a missing endpoint row from a transfer that overruns its slot.
constexpr const char* NO_ENDPOINT = "has no endpoint in this ATT map";
constexpr const char* SLOT_OVERRUN = "runs past the";

// Expects @p statement to throw std::runtime_error whose message contains @p text.
#define EXPECT_RESOLVE_ERROR(statement, text)                                                       \
    EXPECT_THROW(                                                                                   \
        {                                                                                           \
            try {                                                                                   \
                statement;                                                                          \
            } catch (const std::runtime_error& error) {                                             \
                EXPECT_NE(std::string(error.what()).find(text), std::string::npos) << error.what(); \
                throw;                                                                              \
            }                                                                                       \
        },                                                                                          \
        std::runtime_error)

// SMC (0, 1) at selector 0 and eth core (4, 0) at selector 1.
constexpr uint16_t FULL_TILE_WORDS_WITH_ETH_CORE[] = {0x040, 0x004};

constexpr size_t index_of(att::WindowClass role) { return static_cast<size_t>(role); }

tt_xy_pair dram_core(uint32_t mimir, uint32_t cce) { return {2 * mimir + cce, 0}; }

tt_xy_pair smc_core(uint32_t mimir) { return {mimir, 1}; }

tt_xy_pair eth_core(uint32_t hsio, uint32_t cce) { return {4 + cce, hsio}; }

struct ExpectedWindow {
    att::WindowClass role;
    uint64_t compare;
    uint32_t mask_bits;
    uint32_t endpoint_shift;
    uint32_t endpoint_size;
    // Selector -> handle, every populated row of the role.
    std::map<uint32_t, tt_xy_pair> rows;
};

std::map<uint32_t, tt_xy_pair> smc_rows() { return {{0, smc_core(0)}, {1, smc_core(1)}}; }

std::map<uint32_t, tt_xy_pair> dram_core_rows(uint32_t (*selector)(uint32_t, uint32_t)) {
    std::map<uint32_t, tt_xy_pair> rows;
    for (uint32_t mimir = 0; mimir < 2; ++mimir) {
        for (uint32_t cce = 0; cce < 2; ++cce) {
            rows.emplace(selector(mimir, cce), dram_core(mimir, cce));
        }
    }
    return rows;
}

std::map<uint32_t, tt_xy_pair> eth_core_rows(uint32_t (*selector)(uint32_t, uint32_t)) {
    std::map<uint32_t, tt_xy_pair> rows;
    for (uint32_t hsio = 0; hsio < 4; ++hsio) {
        for (uint32_t cce = 0; cce < 2; ++cce) {
            rows.emplace(selector(hsio, cce), eth_core(hsio, cce));
        }
    }
    return rows;
}

void expect_window(const att::MapData& map, const ExpectedWindow& expected) {
    const size_t index = index_of(expected.role);
    SCOPED_TRACE("role " + std::to_string(index));
    const att::Window& window = map.windows[index];
    EXPECT_EQ(window.compare, expected.compare);
    EXPECT_EQ(window.mask_bits, expected.mask_bits);
    EXPECT_EQ(window.endpoint_shift, expected.endpoint_shift);
    EXPECT_EQ(window.endpoint_size, expected.endpoint_size);
    EXPECT_EQ(window.endpoint_table_offset, 0);
    EXPECT_FALSE(window.translate_address);

    const att::Table<uint16_t>& words = map.endpoint_words[index];
    size_t populated = 0;
    for (uint32_t selector = 0; selector < words.size(); ++selector) {
        if (words[selector] == att::ENDPOINT_UNPOPULATED) {
            continue;
        }
        ++populated;
        const auto row = expected.rows.find(selector);
        ASSERT_NE(row, expected.rows.end()) << "selector " << selector << " is populated";
        EXPECT_EQ(words[selector] & 0x3f, row->second.x) << "selector " << selector;
        EXPECT_EQ(words[selector] >> 6, row->second.y) << "selector " << selector;
    }
    EXPECT_EQ(populated, expected.rows.size());
}

void expect_local_ranges(const att::MapData& map) {
    const auto expect_range = [&map](att::WindowClass role, uint64_t base, uint64_t size) {
        SCOPED_TRACE("role " + std::to_string(index_of(role)));
        EXPECT_EQ(map.local_range[index_of(role)].base, base);
        EXPECT_EQ(map.local_range[index_of(role)].size, size);
    };
    expect_range(att::WindowClass::WORKER, 0, 0);
    expect_range(att::WindowClass::DRAM, 0, 0);
    expect_range(att::WindowClass::FULL_TILE, 0, 0);
    expect_range(att::WindowClass::DRAM_CCE_L1, DRAM_CCE_L1_BASE, 4 * GiB);
    expect_range(att::WindowClass::DRAM_CCE_CTRL, CCE_CTRL_BASE, 16 * MiB);
    expect_range(att::WindowClass::ETH_CCE_L1, 0, 0);
    expect_range(att::WindowClass::ETH_CCE_CTRL, CCE_CTRL_BASE, 16 * MiB);
}

}  // namespace

TEST(GrendelChipletAttMap, ChipletLocalTableHoldsItsWindowsRowsAndRanges) {
    const att::MapData& map = att::GRENDEL_CHIPLET_LOCAL_MAP;

    EXPECT_TRUE(map.endpoint_words[index_of(att::WindowClass::WORKER)].empty());
    expect_window(map, {att::WindowClass::FULL_TILE, 0x0, 28, 27, 1, smc_rows()});
    expect_window(map, {att::WindowClass::DRAM, 0x8'0000'0000, 35, 33, 2, dram_core_rows([](uint32_t i, uint32_t c) {
                            return 2 * i + c;
                        })});
    expect_window(
        map, {att::WindowClass::DRAM_CCE_L1, 0x4000'0000, 24, 22, 2, dram_core_rows([](uint32_t i, uint32_t c) {
                  return 2 * i + c;
              })});
    expect_window(map, {att::WindowClass::DRAM_CCE_CTRL, 0x0, 28, 24, 4, dram_core_rows([](uint32_t i, uint32_t c) {
                            return 8 * i + 2 + c;
                        })});
    expect_window(map, {att::WindowClass::ETH_CCE_L1, 0x2000'0000, 29, 22, 7, eth_core_rows([](uint32_t h, uint32_t c) {
                            return 16 * h + 10 + c;
                        })});
    expect_window(
        map, {att::WindowClass::ETH_CCE_CTRL, 0x2000'0000, 29, 24, 5, eth_core_rows([](uint32_t h, uint32_t c) {
                  return 4 * h + c;
              })});
    expect_local_ranges(map);
}

// These are the values tt-metal's Quasar HAL must hold.
TEST(GrendelChipletAttMap, SpaTableHoldsItsWindowsRowsAndRanges) {
    const att::MapData& map = att::GRENDEL_CHIPLET_SPA_MAP;

    EXPECT_TRUE(map.endpoint_words[index_of(att::WindowClass::WORKER)].empty());
    expect_window(
        map, {att::WindowClass::DRAM, 0x1'0000'0000'0000, 38, 33, 5, dram_core_rows([](uint32_t i, uint32_t c) {
                  return 16 * c + i;
              })});
    expect_window(
        map, {att::WindowClass::DRAM_CCE_L1, 0x12'8000'0000, 27, 22, 5, dram_core_rows([](uint32_t i, uint32_t c) {
                  return 2 * i + c;
              })});
    expect_window(map, {att::WindowClass::FULL_TILE, 0x13'0000'0000, 31, 27, 4, smc_rows()});
    expect_window(
        map, {att::WindowClass::DRAM_CCE_CTRL, 0x13'0000'0000, 31, 24, 7, dram_core_rows([](uint32_t i, uint32_t c) {
                  return 8 * i + 2 + c;
              })});
    expect_window(
        map, {att::WindowClass::ETH_CCE_L1, 0x12'0000'0000, 30, 22, 8, eth_core_rows([](uint32_t h, uint32_t c) {
                  return 16 * (h + 1) + 10 + c;
              })});
    expect_window(
        map, {att::WindowClass::ETH_CCE_CTRL, 0x12'0000'0000, 30, 24, 6, eth_core_rows([](uint32_t h, uint32_t c) {
                  return 4 * (h + 1) + c;
              })});
    expect_local_ranges(map);
}

TEST(GrendelChipletAttMap, DramWindowIsIndexedByChannel) {
    const att::EndpointResolver local(att::GRENDEL_CHIPLET_LOCAL_MAP);
    // Each DRAM core has its own 8 GiB slot; both cores of a Mimir reach the same GDDR.
    EXPECT_EQ(local.resolve(dram_core(0, 0), CoreType::DRAM, 0, 4), 0x8'0000'0000ULL);
    EXPECT_EQ(local.resolve(dram_core(0, 1), CoreType::DRAM, 0, 4), 0xA'0000'0000ULL);
    EXPECT_EQ(local.resolve(dram_core(1, 0), CoreType::DRAM, 0, 4), 0xC'0000'0000ULL);
    EXPECT_EQ(local.resolve(dram_core(1, 1), CoreType::DRAM, 0, 4), 0xE'0000'0000ULL);

    // SPA: CCE c of Mimir i takes D2D view c, selector i + 16c.
    const att::EndpointResolver spa(att::GRENDEL_CHIPLET_SPA_MAP);
    EXPECT_EQ(spa.resolve(dram_core(0, 0), CoreType::DRAM, 0, 4), 0x1'0000'0000'0000ULL);
    EXPECT_EQ(spa.resolve(dram_core(1, 0), CoreType::DRAM, 0, 4), 0x1'0002'0000'0000ULL);
    EXPECT_EQ(spa.resolve(dram_core(0, 1), CoreType::DRAM, 0, 4), 0x1'0020'0000'0000ULL);
    EXPECT_EQ(spa.resolve(dram_core(1, 1), CoreType::DRAM, 0, 4), 0x1'0022'0000'0000ULL);
}

TEST(GrendelChipletAttMap, DramCceControlOffsetIsRelativeToOneCce) {
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);

    // CCE c of Mimir i: control view at i * 128 MiB + 0x0200'0000 + c * 16 MiB.
    EXPECT_EQ(resolver.resolve(dram_core(0, 0), CoreType::DRAM, CCE_CTRL_BASE, 8), 0x0200'0000ULL);
    EXPECT_EQ(resolver.resolve(dram_core(0, 1), CoreType::DRAM, CCE_CTRL_BASE, 8), 0x0300'0000ULL);
    EXPECT_EQ(resolver.resolve(dram_core(0, 1), CoreType::DRAM, CCE_CTRL_BASE + PF_CTRL_RESET, 8), 0x0320'0000ULL);
    EXPECT_EQ(resolver.resolve(dram_core(1, 0), CoreType::DRAM, CCE_CTRL_BASE + PF_CTRL_RESET, 8), 0x0A20'0000ULL);
    EXPECT_EQ(resolver.resolve(dram_core(1, 1), CoreType::DRAM, CCE_CTRL_BASE, 8), 0x0B00'0000ULL);

    // The same number as a GDDR offset stays in the GDDR window.
    EXPECT_EQ(resolver.resolve(dram_core(0, 0), CoreType::DRAM, 0x0200'0000, 8), 0x8'0200'0000ULL);

    // A register access may not run past the CCE's 16 MiB control view.
    EXPECT_RESOLVE_ERROR(
        resolver.resolve(dram_core(0, 0), CoreType::DRAM, CCE_CTRL_BASE + 16 * MiB - 4, 8), SLOT_OVERRUN);
    // The message gives the offset within the control view as well as the caller's.
    EXPECT_RESOLVE_ERROR(
        resolver.resolve(dram_core(0, 0), CoreType::DRAM, CCE_CTRL_BASE + 16 * MiB - 4, 8),
        "at offset 0x2100fffffc (0xfffffc within the window) runs past the 0x1000000 byte slot");
}

TEST(GrendelChipletAttMap, DramCoreL1TagSelectsPerChannelSram) {
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);

    EXPECT_EQ(resolver.resolve(dram_core(0, 0), CoreType::DRAM, DRAM_CCE_L1_BASE + 0x800, 4), 0x4000'0800ULL);
    EXPECT_EQ(resolver.resolve(dram_core(0, 1), CoreType::DRAM, DRAM_CCE_L1_BASE + 0x800, 4), 0x4040'0800ULL);
    EXPECT_EQ(resolver.resolve(dram_core(1, 0), CoreType::DRAM, DRAM_CCE_L1_BASE + 0x800, 4), 0x4080'0800ULL);
    EXPECT_EQ(resolver.resolve(dram_core(1, 1), CoreType::DRAM, DRAM_CCE_L1_BASE + 0x800, 4), 0x40C0'0800ULL);

    // An offset outside every declared range is GDDR.
    EXPECT_EQ(resolver.resolve(dram_core(0, 0), CoreType::DRAM, 0x800, 4), 0x8'0000'0800ULL);

    // The ranges a DRAM core reaches are disjoint, and lie above its GDDR slot.
    for (const att::MapData* map : {&att::GRENDEL_CHIPLET_LOCAL_MAP, &att::GRENDEL_CHIPLET_SPA_MAP}) {
        const att::LocalRange& sram = map->local_range[index_of(att::WindowClass::DRAM_CCE_L1)];
        const att::LocalRange& control = map->local_range[index_of(att::WindowClass::DRAM_CCE_CTRL)];
        EXPECT_TRUE(sram.base + sram.size <= control.base || control.base + control.size <= sram.base);
        EXPECT_GE(sram.base, map->windows[index_of(att::WindowClass::DRAM)].local_address_limit());
        EXPECT_GE(control.base, map->windows[index_of(att::WindowClass::DRAM)].local_address_limit());
    }
}

// HSIO tile h is at 0x2000'0000 + h * 64 MiB; CCE c's control view is c * 16 MiB above it, and its
// SRAM 0x0280'0000 + c * 4 MiB above it.
TEST(GrendelChipletAttMap, EtherChipletSramAndControlFollowTheHsioTile) {
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    constexpr uint64_t offset = 0x800;

    EXPECT_EQ(resolver.resolve(eth_core(0, 0), CoreType::ETH, offset, 4), 0x2280'0000ULL + offset);
    EXPECT_EQ(resolver.resolve(eth_core(2, 0), CoreType::ETH, offset, 4), 0x2A80'0000ULL + offset);
    EXPECT_EQ(resolver.resolve(eth_core(3, 0), CoreType::ETH, offset, 4), 0x2E80'0000ULL + offset);
    EXPECT_EQ(resolver.resolve(eth_core(2, 1), CoreType::ETH, offset, 4), 0x2AC0'0000ULL + offset);

    EXPECT_EQ(resolver.resolve(eth_core(0, 0), CoreType::ETH, CCE_CTRL_BASE, 8), 0x2000'0000ULL);
    EXPECT_EQ(resolver.resolve(eth_core(2, 0), CoreType::ETH, CCE_CTRL_BASE, 8), 0x2800'0000ULL);
    EXPECT_EQ(resolver.resolve(eth_core(2, 0), CoreType::ETH, CCE_CTRL_BASE + PF_CTRL_RESET, 8), 0x2820'0000ULL);
    EXPECT_EQ(resolver.resolve(eth_core(3, 0), CoreType::ETH, CCE_CTRL_BASE + PF_CTRL_RESET, 8), 0x2C20'0000ULL);
    EXPECT_EQ(resolver.resolve(eth_core(2, 1), CoreType::ETH, CCE_CTRL_BASE, 8), 0x2900'0000ULL);
    EXPECT_EQ(resolver.resolve(eth_core(2, 1), CoreType::ETH, CCE_CTRL_BASE + PF_CTRL_RESET, 8), 0x2920'0000ULL);

    // The three eth core types resolve alike.
    for (const CoreType core_type : {CoreType::ACTIVE_ETH, CoreType::IDLE_ETH}) {
        EXPECT_EQ(resolver.resolve(eth_core(2, 1), core_type, offset, 4), 0x2AC0'0000ULL + offset);
        EXPECT_EQ(resolver.resolve(eth_core(2, 1), core_type, CCE_CTRL_BASE, 8), 0x2900'0000ULL);
    }

    // An eth handle has no config aperture.
    EXPECT_RESOLVE_ERROR(resolver.resolve(eth_core(0, 0), CoreType::ARC, 0, 4), NO_ENDPOINT);

    // A DRAM core's CCE SRAM is unaffected by the eth rows.
    EXPECT_EQ(resolver.resolve(dram_core(0, 0), CoreType::DRAM, DRAM_CCE_L1_BASE, 4), 0x4000'0000ULL);
}

TEST(GrendelChipletAttMap, SmcResolvesToItsMimirConfigAperture) {
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);

    for (uint32_t mimir = 0; mimir < 2; ++mimir) {
        EXPECT_EQ(resolver.resolve(smc_core(mimir), CoreType::SMC, 0, 4), mimir * 128 * MiB);
        EXPECT_EQ(resolver.resolve(smc_core(mimir), CoreType::ARC, 0x100, 4), mimir * 128 * MiB + 0x100);
    }
    // A handle with no SMC row is refused.
    EXPECT_RESOLVE_ERROR(resolver.resolve(tt_xy_pair(2, 1), CoreType::SMC, 0, 4), NO_ENDPOINT);
}

TEST(GrendelChipletAttMap, PackageDramCceSramMatchesGoldenAddressMap) {
    const att::EndpointResolver spa(att::GRENDEL_CHIPLET_SPA_MAP);

    for (uint32_t mimir = 0; mimir < 2; ++mimir) {
        for (uint32_t cce = 0; cce < 2; ++cce) {
            const uint64_t expected = 0x12'8000'0000ULL + (2 * mimir + cce) * 4 * MiB;
            EXPECT_EQ(spa.resolve(dram_core(mimir, cce), CoreType::DRAM, DRAM_CCE_L1_BASE, 4), expected);
            EXPECT_EQ(att::spa::mimir_cce_sram(att::GRENDEL_CHIPLET_SPA_MAP, mimir, cce), expected);
        }
    }
}

TEST(GrendelChipletAttMap, PackageDramChipletConfigCarriesCceControl) {
    const att::MapData& map = att::GRENDEL_CHIPLET_SPA_MAP;
    const att::EndpointResolver spa(map);

    for (uint32_t mimir = 0; mimir < 2; ++mimir) {
        const uint64_t expected = 0x13'0000'0000ULL + mimir * 128 * MiB;
        EXPECT_EQ(spa.resolve(smc_core(mimir), CoreType::SMC, 0, 4), expected);
        EXPECT_EQ(att::spa::mimir_config(map, mimir), expected);
    }

    // Each CCE's control view is a 16 MiB slot inside its own Mimir's config slot.
    const att::Window& config = map.windows[index_of(att::WindowClass::FULL_TILE)];
    const att::Window& control = map.windows[index_of(att::WindowClass::DRAM_CCE_CTRL)];
    EXPECT_EQ(control.compare, config.compare);
    for (uint32_t mimir = 0; mimir < 2; ++mimir) {
        for (uint32_t cce = 0; cce < 2; ++cce) {
            const uint64_t view = control.make_address(8 * mimir + 2 + cce, 0);
            EXPECT_EQ(config.selector(view), mimir);
            EXPECT_LE(
                view + control.local_address_limit(), config.make_address(mimir, 0) + config.local_address_limit());
        }
    }
}

// The DMRISC remap entries of a Mimir with SPA instance k: its config, both of its CCE SRAMs, and
// its GDDR through D2D view 0.
TEST(GrendelChipletAttMap, DramCceDmriscRemapUsesPackageWindows) {
    const att::MapData& map = att::GRENDEL_CHIPLET_SPA_MAP;

    EXPECT_EQ(att::spa::mimir_config(map, 0), 0x13'0000'0000ULL);
    EXPECT_EQ(att::spa::mimir_cce_sram(map, 0, 0), 0x12'8000'0000ULL);
    EXPECT_EQ(att::spa::gddr(map, 0, 0), 0x1'0000'0000'0000ULL);

    EXPECT_EQ(att::spa::mimir_config(map, 1), 0x13'0800'0000ULL);
    EXPECT_EQ(att::spa::mimir_cce_sram(map, 1, 0), 0x12'8080'0000ULL);
    EXPECT_EQ(att::spa::gddr(map, 0, 1), 0x1'0002'0000'0000ULL);

    // The entries' sizes: 128 MiB of config, two 4 MiB CCE SRAMs, 8 GiB of GDDR.
    EXPECT_EQ(map.windows[index_of(att::WindowClass::FULL_TILE)].local_address_limit(), 128 * MiB);
    EXPECT_EQ(att::spa::mimir_cce_sram(map, 1, 1) - att::spa::mimir_cce_sram(map, 1, 0), 4 * MiB);
    EXPECT_EQ(map.windows[index_of(att::WindowClass::DRAM_CCE_L1)].local_address_limit(), 4 * MiB);
    EXPECT_EQ(att::spa::gddr_size(map), 8 * GiB);

    // D2D view 1 is 16 selectors along.
    EXPECT_EQ(att::spa::gddr(map, 1, 0), 0x1'0020'0000'0000ULL);
}

// Flat addresses of one core per view: Mimir 1 CCE 0's SRAM in both tables; Mimir 1's GDDR through
// DRAM core (3, 0) at 4 GiB + 0x20; Keraunos HSIO 2 CCE 1's SRAM at its native address in both
// tables, and its PF_CTRL_RESET; the start of two Keraunos CCE SRAM slots in the SPA table.
TEST(GrendelChipletAttMap, WorkedExamplesResolveToTheirFlatAddresses) {
    const att::EndpointResolver local(att::GRENDEL_CHIPLET_LOCAL_MAP);
    const att::EndpointResolver spa(att::GRENDEL_CHIPLET_SPA_MAP);

    // 1. SRAM of Mimir 1 CCE 0.
    EXPECT_EQ(local.resolve({2, 0}, CoreType::DRAM, 0x20'0000'1000, 4), 0x4080'1000ULL);
    EXPECT_EQ(spa.resolve({2, 0}, CoreType::DRAM, 0x20'0000'1000, 4), 0x12'8080'1000ULL);

    // 2. GDDR through the view on channel 1, endpoint 1, address_offset 4 GiB, byte 0x20.
    EXPECT_EQ(local.resolve({3, 0}, CoreType::DRAM, 0x1'0000'0020, 4), 0xF'0000'0020ULL);

    // 3. Keraunos HSIO 2 CCE 1, image address 0x40'0100 in its native view, and its PF_CTRL_RESET.
    EXPECT_EQ(local.resolve({5, 2}, CoreType::ETH, 0x40'0100, 4), 0x2AC0'0100ULL);
    EXPECT_EQ(spa.resolve({5, 2}, CoreType::ETH, 0x40'0100, 4), 0x12'0EC0'0100ULL);
    EXPECT_EQ(local.resolve({5, 2}, CoreType::ETH, 0x21'0020'0000, 8), 0x2920'0000ULL);

    EXPECT_EQ(att::spa::hsio_cce_sram(att::GRENDEL_CHIPLET_SPA_MAP, 0, 0), 0x12'0680'0000ULL);
    EXPECT_EQ(att::spa::hsio_cce_sram(att::GRENDEL_CHIPLET_SPA_MAP, 2, 1), 0x12'0EC0'0000ULL);
}

// A Keraunos CCE1's firmware is linked at 4 MiB, so its SRAM is reached both from its slot view and
// from that native view.
TEST(GrendelChipletAttMap, EtherChipletCce1NativeBaseAliasesItsSram) {
    for (const att::MapData* map : {&att::GRENDEL_CHIPLET_LOCAL_MAP, &att::GRENDEL_CHIPLET_SPA_MAP}) {
        const att::EndpointResolver resolver(*map);
        for (uint32_t hsio = 0; hsio < 4; ++hsio) {
            SCOPED_TRACE("hsio " + std::to_string(hsio));
            EXPECT_EQ(
                resolver.resolve(eth_core(hsio, 1), CoreType::ETH, 0x100, 4),
                resolver.resolve(eth_core(hsio, 1), CoreType::ETH, 0x40'0100, 4));
            EXPECT_RESOLVE_ERROR(
                resolver.resolve(eth_core(hsio, 1), CoreType::ETH, 0x40'0000 + 4 * MiB, 4), SLOT_OVERRUN);
            // CCE0 has no native base above zero.
            EXPECT_RESOLVE_ERROR(resolver.resolve(eth_core(hsio, 0), CoreType::ETH, 0x40'0100, 4), SLOT_OVERRUN);
        }
    }
}

TEST(GrendelChipletAttMap, OffsetIsAddedWithinTheWindowGranule) {
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);

    EXPECT_EQ(resolver.resolve(smc_core(0), CoreType::SMC, 0x1234, 4), 0x1234ULL);
    EXPECT_EQ(resolver.resolve(dram_core(0, 1), CoreType::DRAM, 0x40, 4), 0xA'0000'0040ULL);
    EXPECT_EQ(resolver.resolve(eth_core(0, 0), CoreType::ETH, 0x1234, 4), 0x2280'1234ULL);

    // Largest offsets that still land in the same slot.
    EXPECT_EQ(resolver.resolve(dram_core(0, 0), CoreType::DRAM, DRAM_CCE_L1_BASE + 4 * MiB - 4, 4), 0x403F'FFFCULL);
    EXPECT_EQ(resolver.resolve(smc_core(1), CoreType::SMC, 128 * MiB - 4, 4), 0x0FFF'FFFCULL);
}

// An offset at or beyond the slot would carry into the next slot and reach a different core.
TEST(GrendelChipletAttMap, OffsetBeyondWindowGranuleThrows) {
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);

    EXPECT_RESOLVE_ERROR(resolver.resolve(smc_core(0), CoreType::SMC, 128 * MiB, 4), SLOT_OVERRUN);
    EXPECT_RESOLVE_ERROR(resolver.resolve(dram_core(0, 0), CoreType::DRAM, 8 * GiB, 4), SLOT_OVERRUN);
    EXPECT_RESOLVE_ERROR(
        resolver.resolve(dram_core(0, 0), CoreType::DRAM, DRAM_CCE_L1_BASE + 4 * MiB, 4), SLOT_OVERRUN);
    EXPECT_RESOLVE_ERROR(
        resolver.resolve(dram_core(0, 0), CoreType::DRAM, DRAM_CCE_L1_BASE + 4 * MiB - 2, 4), SLOT_OVERRUN);
    EXPECT_RESOLVE_ERROR(resolver.resolve(eth_core(0, 0), CoreType::ETH, 4 * MiB, 4), SLOT_OVERRUN);
}

// A CCE role is chosen only where the map populates it and, for a range-selected role, declares
// its range.
TEST(GrendelChipletAttMap, CceRolesFollowTheMapData) {
    att::MapData no_eth_sram = att::GRENDEL_CHIPLET_LOCAL_MAP;
    no_eth_sram.endpoint_words[index_of(att::WindowClass::ETH_CCE_L1)] = {};
    // Without the role, an eth core falls back to FULL_TILE, which has no row for it.
    EXPECT_RESOLVE_ERROR(
        att::EndpointResolver(no_eth_sram).resolve(eth_core(0, 0), CoreType::ETH, 0x100, 4), NO_ENDPOINT);
    EXPECT_EQ(
        att::EndpointResolver(no_eth_sram).resolve(eth_core(0, 0), CoreType::ETH, CCE_CTRL_BASE, 8), 0x2000'0000ULL);

    // Where FULL_TILE has a row for the eth core, the core resolves through it.
    att::MapData full_tile_eth = no_eth_sram;
    full_tile_eth.endpoint_words[index_of(att::WindowClass::FULL_TILE)] = FULL_TILE_WORDS_WITH_ETH_CORE;
    EXPECT_EQ(att::EndpointResolver(full_tile_eth).resolve(eth_core(0, 0), CoreType::ETH, 0x100, 4), 0x0800'0100ULL);

    att::MapData no_sram_range = att::GRENDEL_CHIPLET_LOCAL_MAP;
    no_sram_range.local_range[index_of(att::WindowClass::DRAM_CCE_L1)] = {};
    // Without the range, the offset is a GDDR offset beyond the slot.
    EXPECT_RESOLVE_ERROR(
        att::EndpointResolver(no_sram_range).resolve(dram_core(0, 0), CoreType::DRAM, DRAM_CCE_L1_BASE, 4),
        SLOT_OVERRUN);

    att::MapData no_control_rows = att::GRENDEL_CHIPLET_LOCAL_MAP;
    no_control_rows.endpoint_words[index_of(att::WindowClass::DRAM_CCE_CTRL)] = {};
    EXPECT_RESOLVE_ERROR(
        att::EndpointResolver(no_control_rows).resolve(dram_core(0, 0), CoreType::DRAM, CCE_CTRL_BASE, 8),
        SLOT_OVERRUN);
    EXPECT_EQ(
        att::EndpointResolver(no_control_rows).resolve(dram_core(0, 0), CoreType::DRAM, DRAM_CCE_L1_BASE, 4),
        0x4000'0000ULL);
}

// The control range of an eth core lies above every offset its SRAM view takes, the native view
// included, so no SRAM offset selects the control view.
TEST(GrendelChipletAttMap, EtherChipletControlRangeLiesAboveItsSramView) {
    for (const att::MapData* map : {&att::GRENDEL_CHIPLET_LOCAL_MAP, &att::GRENDEL_CHIPLET_SPA_MAP}) {
        const att::Table<uint64_t>& native_base = map->native_base[index_of(att::WindowClass::ETH_CCE_L1)];
        uint64_t highest_native_base = 0;
        for (uint32_t row = 0; row < native_base.size(); ++row) {
            highest_native_base = std::max(highest_native_base, native_base[row]);
        }
        EXPECT_EQ(highest_native_base, 4 * MiB);
        const uint64_t sram_view_end =
            highest_native_base + map->windows[index_of(att::WindowClass::ETH_CCE_L1)].local_address_limit();
        EXPECT_GE(map->local_range[index_of(att::WindowClass::ETH_CCE_CTRL)].base, sram_view_end);
    }
}

TEST(GrendelChipletAttMap, CceControlOffsetsMatchTheControlView) {
    EXPECT_EQ(cce::NUM_HARTS, 8u);
    const uint64_t reset_vectors[] = {0x00, 0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38};
    const uint64_t hart_bits[] = {0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x80, 0x100};
    for (uint32_t hart = 0; hart < cce::NUM_HARTS; ++hart) {
        EXPECT_EQ(cce::reset_vector_offset(hart), reset_vectors[hart]);
        EXPECT_EQ(cce::pf_ctrl_reset_hart_bit(hart), hart_bits[hart]);
    }
    EXPECT_EQ(cce::PF_CTRL_RESET_OFFSET, 0x20'0000ULL);
    EXPECT_EQ(cce::PF_CTRL_RESET_UNCORE_BIT, 0x1ULL);

    EXPECT_EQ(cce::DMRISC_REMAP_OFFSET, 0x20'2000ULL);
    EXPECT_EQ(cce::DMRISC_REMAP_ENTRY_STRIDE, 0x20ULL);
    EXPECT_EQ(cce::dmrisc_remap_offset(0, cce::DMRISC_REMAP_START), 0x20'2000ULL);
    EXPECT_EQ(cce::dmrisc_remap_offset(0, cce::DMRISC_REMAP_END), 0x20'2008ULL);
    EXPECT_EQ(cce::dmrisc_remap_offset(0, cce::DMRISC_REMAP_LOCAL_BASE), 0x20'2010ULL);
    EXPECT_EQ(cce::dmrisc_remap_offset(0, cce::DMRISC_REMAP_VALID), 0x20'2018ULL);
    EXPECT_EQ(cce::dmrisc_remap_offset(2, cce::DMRISC_REMAP_START), 0x20'2040ULL);
    EXPECT_EQ(cce::dmrisc_remap_offset(2, cce::DMRISC_REMAP_VALID), 0x20'2058ULL);
}
