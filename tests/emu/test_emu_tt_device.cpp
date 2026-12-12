// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// A Grendel chiplet package on a live emulator model, through the public device API:
// create_tt_device(transport, ...) and TTDevice reads, writes and resets. The transport is the
// emulator AXI command server (IODeviceType::AXI) or an OpenOCD TCL endpoint (IODeviceType::JTAG).
//
// Every test is skipped unless exactly one of two variables names the endpoint:
// - TT_UMD_EMU_SERVER=host:port, the AXI command server.
// - TT_UMD_EMU_JTAG_SERVER=host:port, the OpenOCD TCL endpoint. TT_UMD_EMU_JTAG_CHAIN is then the
//   chain position of each bus, in bus order and comma separated ("1,2,0" for mmk on a chained
//   session); unset means position 0 on a one-bus package. TT_UMD_EMU_JTAG_V1=1 selects JTAG2AXI V1;
//   unset selects V2.
// TT_UMD_EMU_SOC_DESC is the package descriptor (default: the one-Mimir descriptor); it must match
// the model.
//
// The tests attach to a model that bring-up has already configured and do not send INIT, which is a
// full model reset on the emulator and drops that bring-up. Set TT_UMD_EMU_INIT=1 only against a
// register-map mock server, which has no harts: it also enables the checks that release harts or
// hold a Mimir CCE's uncore, either of which leaves an emulated model unusable for later clients.
//
// TT_UMD_EMU_DRAM=1 enables the GDDR test. Set it only on a model whose bring-up trains GDDR: an
// access to untrained GDDR stalls the testbench AXI master for the rest of the session.
//
// Expected addresses are computed from the chiplet-local table, and checked on the device by reading
// the flat address back through a LITERAL coordinate, which the device does not fold.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/package_layout.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt::umd;
using tt::CoordSystem;
using tt::CoreType;

namespace emu_tt_device_test {

// Core-local ranges of a CCE's SRAM (on a DRAM core) and control view, and offsets in the control view.
constexpr uint64_t DRAM_CCE_L1_RANGE = 0x20'0000'0000;
constexpr uint64_t CCE_CTRL_RANGE = 0x21'0000'0000;
constexpr uint64_t PF_CTRL_RESET = 0x20'0000;
constexpr uint64_t DMRISC_REMAP = 0x20'2000;
constexpr uint32_t CCE_HARTS = 8;
// PF_CTRL_RESET: bit 0 is the uncore, bits 1..8 harts 0..7; 1 = released.
constexpr uint64_t UNCORE_RELEASED = 0x1;

// The Mimir SMC's SRAM in its config aperture. It is the one memory a Mimir serves before any CCE or
// GDDR bring-up.
constexpr uint64_t SMC_SRAM_OFFSET = 0x6'0000;

IODeviceType transport_from_env() {
    return std::getenv("TT_UMD_EMU_JTAG_SERVER") != nullptr ? IODeviceType::JTAG : IODeviceType::AXI;
}

// The endpoint TT_UMD_EMU_JTAG_SERVER or TT_UMD_EMU_SERVER names, or nothing, with the reason in
// `why`, when both or neither are set, or a variable in use does not have the form the file header gives.
std::optional<EndpointDiscoveryOptions> endpoint_from_env(std::string& why) {
    if (std::getenv("TT_UMD_EMU_JTAG_SERVER") != nullptr && std::getenv("TT_UMD_EMU_SERVER") != nullptr) {
        why = "TT_UMD_EMU_SERVER and TT_UMD_EMU_JTAG_SERVER are both set; set the one for the transport to test.";
        return std::nullopt;
    }
    const bool jtag = transport_from_env() == IODeviceType::JTAG;
    const std::string variable = jtag ? "TT_UMD_EMU_JTAG_SERVER" : "TT_UMD_EMU_SERVER";
    const char* spec = std::getenv(variable.c_str());
    if (spec == nullptr) {
        why = "Set TT_UMD_EMU_SERVER=host:port, or TT_UMD_EMU_JTAG_SERVER=host:port, to run this test.";
        return std::nullopt;
    }
    const std::string text(spec);
    const size_t colon = text.rfind(':');
    const std::string port = colon == std::string::npos ? "" : text.substr(colon + 1);
    const bool digits = !port.empty() && port.size() <= 5 && port.find_first_not_of("0123456789") == std::string::npos;
    const unsigned long number = digits ? std::stoul(port) : 0;
    if (colon == 0 || number == 0 || number > 65535) {
        why = variable + "='" + text + "' is not host:port with a port from 1 to 65535.";
        return std::nullopt;
    }
    EndpointDiscoveryOptions endpoint;
    endpoint.host = text.substr(0, colon);
    endpoint.port = static_cast<uint16_t>(number);
    if (!jtag) {
        endpoint.skip_init = std::getenv("TT_UMD_EMU_INIT") == nullptr;
        return endpoint;
    }
    if (const char* v1 = std::getenv("TT_UMD_EMU_JTAG_V1")) {
        if (std::string(v1) != "1") {
            why = "TT_UMD_EMU_JTAG_V1='" + std::string(v1) + "' is not 1; unset it for JTAG2AXI V2.";
            return std::nullopt;
        }
        endpoint.jtag2axi_version = Jtag2AxiVersion::V1;
    }
    if (const char* chain = std::getenv("TT_UMD_EMU_JTAG_CHAIN")) {
        // std::getline reports no field after a trailing comma, so the end of the list is checked here.
        const std::string list(chain);
        bool well_formed = !list.empty() && list.back() != ',';
        std::stringstream positions(list);
        std::string position;
        while (well_formed && std::getline(positions, position, ',')) {
            well_formed = !position.empty() && position.size() <= 9 &&
                          position.find_first_not_of("0123456789") == std::string::npos;
            if (well_formed) {
                endpoint.chain_positions.push_back(static_cast<uint32_t>(std::stoul(position)));
            }
        }
        if (!well_formed) {
            why = "TT_UMD_EMU_JTAG_CHAIN='" + list + "' is not a comma-separated list of positions.";
            return std::nullopt;
        }
    }
    return endpoint;
}

std::shared_ptr<SocArchDescriptor> package_descriptor() {
    if (const char* path = std::getenv("TT_UMD_EMU_SOC_DESC")) {
        return std::make_shared<SocArchDescriptor>(path);
    }
    return std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mimir_1x1.yaml"));
}

std::unique_ptr<TTDevice> open_device(
    const std::shared_ptr<SocArchDescriptor>& descriptor, const EndpointDiscoveryOptions& endpoint) {
    std::unique_ptr<TTDevice> device = create_tt_device(transport_from_env(), endpoint, descriptor);
    device->init_device();
    return device;
}

CoreCoord smc_core(tt_xy_pair handle) { return CoreCoord(handle, CoreType::SMC, CoordSystem::NOC0); }

CoreCoord dram_core(tt_xy_pair handle) { return CoreCoord(handle, CoreType::DRAM, CoordSystem::NOC0); }

CoreCoord eth_core(tt_xy_pair handle) { return CoreCoord(handle, CoreType::ETH, CoordSystem::NOC0); }

uint64_t read_flat(TTDevice& device, uint64_t flat) {
    uint64_t value = 0;
    device.read_data(&value, CoreCoord(0, 0, CoreType::UNSPECIFIED, CoordSystem::LITERAL), flat, sizeof(value));
    return value;
}

uint32_t read_flat32(TTDevice& device, uint64_t flat) {
    uint32_t value = 0;
    device.read_data(&value, CoreCoord(0, 0, CoreType::UNSPECIFIED, CoordSystem::LITERAL), flat, sizeof(value));
    return value;
}

uint64_t hart_mask(uint64_t pf_ctrl_reset) { return (pf_ctrl_reset >> 1) & 0xFF; }

#define SKIP_WITHOUT_SERVER(endpoint)                  \
    std::string endpoint##_why;                        \
    auto endpoint = endpoint_from_env(endpoint##_why); \
    if (!endpoint.has_value()) {                       \
        GTEST_SKIP() << endpoint##_why;                \
    }

// A write through a core handle lands at the flat address the chiplet-local table gives for it.
TEST(EmuTTDevice, WriteLandsAtTheResolvedFlatAddress) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);

    const tt_xy_pair smc = descriptor->get_package_layout().mimirs.front().smc;
    const uint32_t written = 0xC0FFEE01;
    device->write_data(&written, smc_core(smc), SMC_SRAM_OFFSET, sizeof(written));

    uint32_t read_back = 0;
    device->read_data(&read_back, smc_core(smc), SMC_SRAM_OFFSET, sizeof(read_back));
    EXPECT_EQ(read_back, written);

    // A device that stored the word elsewhere fails here even though its own read above succeeds.
    const uint64_t flat = resolver.resolve(smc, CoreType::SMC, SMC_SRAM_OFFSET, sizeof(written));
    EXPECT_EQ(read_flat32(*device, flat), written);
}

// The flat address follows the offset; it is not pinned to a window base.
TEST(EmuTTDevice, ConsecutiveOffsetsAddressDistinctWords) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    auto device = open_device(descriptor, *endpoint);
    const CoreCoord smc = smc_core(descriptor->get_package_layout().mimirs.front().smc);

    const uint32_t first = 0xAAAA1111;
    const uint32_t second = 0xBBBB2222;
    device->write_data(&first, smc, SMC_SRAM_OFFSET, sizeof(first));
    device->write_data(&second, smc, SMC_SRAM_OFFSET + sizeof(first), sizeof(second));

    uint32_t read_first = 0;
    uint32_t read_second = 0;
    device->read_data(&read_first, smc, SMC_SRAM_OFFSET, sizeof(read_first));
    device->read_data(&read_second, smc, SMC_SRAM_OFFSET + sizeof(first), sizeof(read_second));
    EXPECT_EQ(read_first, first);
    EXPECT_EQ(read_second, second);

    // Both words in one transfer.
    uint64_t both = 0;
    device->read_data(&both, smc, SMC_SRAM_OFFSET, sizeof(both));
    EXPECT_EQ(both, (uint64_t{second} << 32) | first);
}

TEST(EmuTTDevice, DramCceSramChannelsDoNotAlias) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    const PackageLayout& layout = descriptor->get_package_layout();
    constexpr uint64_t OFFSET = DRAM_CCE_L1_RANGE + 0x800;

    uint32_t index = 0;
    for (const MimirInfo& mimir : layout.mimirs) {
        for (const tt_xy_pair& cce : mimir.cce) {
            const uint32_t value = 0xC0FFEE10 + index++;
            device->write_data(&value, dram_core(cce), OFFSET, sizeof(value));
        }
    }

    index = 0;
    for (const MimirInfo& mimir : layout.mimirs) {
        for (const tt_xy_pair& cce : mimir.cce) {
            const uint32_t expected = 0xC0FFEE10 + index++;
            uint32_t read_back = 0;
            device->read_data(&read_back, dram_core(cce), OFFSET, sizeof(read_back));
            EXPECT_EQ(read_back, expected) << dram_core(cce).str();
            const uint64_t flat = resolver.resolve(cce, CoreType::DRAM, OFFSET, sizeof(expected));
            EXPECT_EQ(read_flat32(*device, flat), expected) << dram_core(cce).str();
        }
    }
}

TEST(EmuTTDevice, SmcSramDoesNotAliasAcrossDramChiplets) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    const PackageLayout& layout = descriptor->get_package_layout();
    if (layout.mimirs.size() < 2) {
        GTEST_SKIP() << "Needs a package descriptor with two Mimirs.";
    }
    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    constexpr uint64_t OFFSET = SMC_SRAM_OFFSET + 0x100;

    for (const MimirInfo& mimir : layout.mimirs) {
        const uint32_t value = 0x51AC0000 + mimir.instance;
        device->write_data(&value, smc_core(mimir.smc), OFFSET, sizeof(value));
    }
    for (const MimirInfo& mimir : layout.mimirs) {
        const uint32_t expected = 0x51AC0000 + mimir.instance;
        uint32_t read_back = 0;
        device->read_data(&read_back, smc_core(mimir.smc), OFFSET, sizeof(read_back));
        EXPECT_EQ(read_back, expected) << mimir.instance;
        const uint64_t flat = resolver.resolve(mimir.smc, CoreType::SMC, OFFSET, sizeof(expected));
        EXPECT_EQ(read_flat32(*device, flat), expected) << mimir.instance;
    }
}

// Bring-up leaves each Mimir CCE with its harts held. The emulated model is left that way: a released
// hart fetches from its reset vector, and that fetch can stall the testbench AXI master for every
// later client.
TEST(EmuTTDevice, DramCceResetVectorAndAllHartResetUseTheDevice) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    const bool mock_server = !endpoint->skip_init;

    uint32_t index = 0;
    for (const MimirInfo& mimir : descriptor->get_package_layout().mimirs) {
        for (const tt_xy_pair& cce : mimir.cce) {
            const CoreCoord core = dram_core(cce);
            const auto control = [&](uint64_t offset) {
                return resolver.resolve(cce, CoreType::DRAM, CCE_CTRL_RANGE + offset, sizeof(uint64_t));
            };
            const uint64_t harts_before = hart_mask(read_flat(*device, control(PF_CTRL_RESET)));

            // Releasing the uncore keeps the harts as they are and writes the DMRISC remap entries.
            device->deassert_risc_reset(core, RiscType::NEO_DM_UNCORE, false);
            uint64_t reset = read_flat(*device, control(PF_CTRL_RESET));
            EXPECT_EQ(reset & UNCORE_RELEASED, UNCORE_RELEASED) << core.str();
            EXPECT_EQ(hart_mask(reset), harts_before) << core.str();

            // Entries 0..2 map this Mimir's config aperture, both CCE SRAMs and its GDDR, as the
            // package addresses its CCEs use, onto chiplet-local addresses.
            const uint64_t k = mimir.instance;
            const uint64_t remap[3][3] = {
                {0x13'0000'0000 + k * 0x800'0000, 0x13'0000'0000 + (k + 1) * 0x800'0000, 0x0},
                {0x12'8000'0000 + k * 0x80'0000, 0x12'8000'0000 + (k + 1) * 0x80'0000, 0x4000'0000},
                {0x1'0000'0000'0000 + k * 0x2'0000'0000, 0x1'0000'0000'0000 + (k + 1) * 0x2'0000'0000, 0x8'0000'0000},
            };
            for (uint32_t entry = 0; entry < 3; ++entry) {
                const uint64_t base = DMRISC_REMAP + 0x20 * entry;
                EXPECT_EQ(read_flat(*device, control(base + 0x00)), remap[entry][0]) << core.str() << " " << entry;
                EXPECT_EQ(read_flat(*device, control(base + 0x08)), remap[entry][1]) << core.str() << " " << entry;
                EXPECT_EQ(read_flat(*device, control(base + 0x10)), remap[entry][2]) << core.str() << " " << entry;
                EXPECT_EQ(read_flat(*device, control(base + 0x18)), 1u) << core.str() << " " << entry;
            }

            // A reset vector is one 64-bit register per hart; each write reaches its own hart only.
            for (uint32_t hart = 0; hart < CCE_HARTS; ++hart) {
                const uint64_t vector = 0x123400 + index * 0x1000 + hart * 0x100;
                device->write_ctrl(
                    &vector, core, CCE_CTRL_RANGE + 8 * hart, sizeof(vector), NocId::NOC0, RegisterAccessWidth::BITS64);
            }
            for (uint32_t hart = 0; hart < CCE_HARTS; ++hart) {
                const uint64_t vector = 0x123400 + index * 0x1000 + hart * 0x100;
                EXPECT_EQ(read_flat(*device, control(8 * hart)), vector) << core.str() << " hart " << hart;
            }
            // The same value for every hart, as a firmware load leaves them.
            for (uint32_t hart = 0; hart < CCE_HARTS; ++hart) {
                const uint64_t vector = 0x123400 + index * 0x1000;
                device->write_ctrl(
                    &vector, core, CCE_CTRL_RANGE + 8 * hart, sizeof(vector), NocId::NOC0, RegisterAccessWidth::BITS64);
                EXPECT_EQ(read_flat(*device, control(8 * hart)), vector) << core.str() << " hart " << hart;
            }
            ++index;

            // Holding one hart moves neither the uncore nor another hart.
            device->assert_risc_reset(core, RiscType::DM0);
            reset = read_flat(*device, control(PF_CTRL_RESET));
            EXPECT_EQ(reset & UNCORE_RELEASED, UNCORE_RELEASED) << core.str();
            EXPECT_EQ(hart_mask(reset), harts_before & ~uint64_t{1}) << core.str();
            const RiscType state = device->get_risc_reset_state(core);
            EXPECT_NE(state & RiscType::DM0, RiscType::NONE) << core.str();
            EXPECT_EQ(state & RiscType::NEO_DM_UNCORE, RiscType::NONE) << core.str();

            if (!mock_server) {
                continue;
            }

            device->deassert_risc_reset(core, RiscType::ALL, false);
            reset = read_flat(*device, control(PF_CTRL_RESET));
            EXPECT_EQ(reset & UNCORE_RELEASED, UNCORE_RELEASED) << core.str();
            EXPECT_EQ(hart_mask(reset), 0xFFu) << core.str();

            device->assert_risc_reset(core, RiscType::DM0);
            reset = read_flat(*device, control(PF_CTRL_RESET));
            EXPECT_EQ(reset & UNCORE_RELEASED, UNCORE_RELEASED) << core.str();
            EXPECT_EQ(hart_mask(reset), 0xFEu) << core.str();

            device->assert_risc_reset(core, RiscType::ALL);
            reset = read_flat(*device, control(PF_CTRL_RESET));
            EXPECT_EQ(reset & UNCORE_RELEASED, 0u) << core.str();
            EXPECT_EQ(hart_mask(reset), 0u) << core.str();

            device->deassert_risc_reset(core, RiscType::NEO_DM_UNCORE, false);
            reset = read_flat(*device, control(PF_CTRL_RESET));
            EXPECT_EQ(reset & UNCORE_RELEASED, UNCORE_RELEASED) << core.str();
            EXPECT_EQ(hart_mask(reset), 0u) << core.str();
        }
    }
}

// On a Keraunos CCE a reset call moves the harts and never the uncore: holding the uncore stalls the
// CCE's AXI master, and bring-up owns it. Harts are released on a mock server only.
TEST(EmuTTDevice, EtherChipletHartResetLeavesTheUncore) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    const PackageLayout& layout = descriptor->get_package_layout();
    if (!layout.ethernet_chiplet.has_value()) {
        GTEST_SKIP() << "The descriptor has no ethernet chiplet.";
    }
    const std::vector<EthernetChipletCce>& cces = layout.ethernet_chiplet->cces;
    ASSERT_FALSE(cces.empty());

    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    constexpr uint64_t OFFSET = 0x800;

    for (size_t index = 0; index < cces.size(); ++index) {
        const tt_xy_pair handle = cces[index].core;
        const CoreCoord core = eth_core(handle);
        const uint64_t reset_flat =
            resolver.resolve(handle, CoreType::ETH, CCE_CTRL_RANGE + PF_CTRL_RESET, sizeof(uint64_t));
        const uint64_t uncore_before = read_flat(*device, reset_flat) & UNCORE_RELEASED;

        const uint32_t written = 0xA5A50000u + static_cast<uint32_t>(index);
        device->write_data(&written, core, OFFSET, sizeof(written));

        // ALL holds the harts only; on a Mimir CCE it would hold the uncore too.
        device->assert_risc_reset(core, RiscType::ALL);
        const uint64_t held = read_flat(*device, reset_flat);
        EXPECT_EQ(held & UNCORE_RELEASED, uncore_before) << core.str();
        EXPECT_EQ(hart_mask(held), 0u) << core.str();
        EXPECT_EQ(device->get_risc_reset_state(core) & RiscType::NEO_DM_UNCORE, RiscType::NONE) << core.str();

        // An uncore-only selection does nothing.
        device->assert_risc_reset(core, RiscType::NEO_DM_UNCORE);
        device->deassert_risc_reset(core, RiscType::NEO_DM_UNCORE, false);
        EXPECT_EQ(read_flat(*device, reset_flat), held) << core.str();

        // The CCE's SRAM stays reachable with its harts held.
        uint32_t read_back = 0;
        device->read_data(&read_back, core, OFFSET, sizeof(read_back));
        EXPECT_EQ(read_back, written) << core.str();
        const uint64_t flat = resolver.resolve(handle, CoreType::ETH, OFFSET, sizeof(written));
        EXPECT_EQ(read_flat32(*device, flat), written) << core.str();

        if (!endpoint->skip_init) {
            device->deassert_risc_reset(core, RiscType::ALL, false);
            const uint64_t released = read_flat(*device, reset_flat);
            EXPECT_EQ(released & UNCORE_RELEASED, uncore_before) << core.str();
            EXPECT_EQ(hart_mask(released), 0xFFu) << core.str();
        }
    }

    // A second attach, which sends no INIT, finds what the first left.
    device.reset();
    EndpointDiscoveryOptions attach = *endpoint;
    attach.skip_init = true;
    auto second = open_device(descriptor, attach);
    for (size_t index = 0; index < cces.size(); ++index) {
        uint32_t read_back = 0;
        second->read_data(&read_back, eth_core(cces[index].core), OFFSET, sizeof(read_back));
        EXPECT_EQ(read_back, 0xA5A50000u + static_cast<uint32_t>(index)) << eth_core(cces[index].core).str();
    }
}

// Each Keraunos CCE has its own PF_CTRL_RESET, and holding one CCE's harts leaves every other CCE's
// reset word alone. The harts stay held at the end.
TEST(EmuTTDevice, EtherChipletControlWindowsDoNotAlias) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    const PackageLayout& layout = descriptor->get_package_layout();
    if (!layout.ethernet_chiplet.has_value()) {
        GTEST_SKIP() << "The descriptor has no ethernet chiplet.";
    }
    const std::vector<EthernetChipletCce>& cces = layout.ethernet_chiplet->cces;
    ASSERT_FALSE(cces.empty());

    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);

    std::vector<uint64_t> reset_flats;
    std::vector<uint64_t> before;
    for (const EthernetChipletCce& cce : cces) {
        const uint64_t flat =
            resolver.resolve(cce.core, CoreType::ETH, CCE_CTRL_RANGE + PF_CTRL_RESET, sizeof(uint64_t));
        const uint64_t value = read_flat(*device, flat);
        reset_flats.push_back(flat);
        before.push_back(value);
    }

    for (size_t i = 0; i < reset_flats.size(); ++i) {
        for (size_t j = i + 1; j < reset_flats.size(); ++j) {
            EXPECT_NE(reset_flats[i], reset_flats[j])
                << eth_core(cces[i].core).str() << " and " << eth_core(cces[j].core).str()
                << " share one PF_CTRL_RESET address";
        }
    }

    // CCEs held by an earlier iteration stay held; CCEs not yet touched keep the word they had.
    for (size_t index = 0; index < cces.size(); ++index) {
        device->assert_risc_reset(eth_core(cces[index].core), RiscType::ALL_NEO_DMS);
        for (size_t other = 0; other < cces.size(); ++other) {
            const uint64_t value = read_flat(*device, reset_flats[other]);
            EXPECT_EQ(value & UNCORE_RELEASED, before[other] & UNCORE_RELEASED)
                << "holding " << eth_core(cces[index].core).str() << " moved the uncore bit of "
                << eth_core(cces[other].core).str();
            if (other <= index) {
                EXPECT_EQ(hart_mask(value), 0u) << eth_core(cces[other].core).str() << " did not hold its harts";
            } else {
                EXPECT_EQ(value, before[other]) << "holding " << eth_core(cces[index].core).str() << " changed "
                                                << eth_core(cces[other].core).str();
            }
        }
    }
}

// Times one write and checks its first and last word. A transfer of whole words is one bus transfer,
// which either transport issues as 32-bit accesses: the emulator AXI one under one chiplet select, the
// JTAG one as one TCL command per access.
void time_sram_write(TTDevice& device, const CoreCoord& core, const char* label, uint64_t offset, size_t size) {
    std::vector<uint8_t> payload(size, 0);
    const uint32_t first = 0xA5A50000u + static_cast<uint32_t>(size & 0xFFFFu);
    const uint32_t last = 0x5A5A0000u + static_cast<uint32_t>(size & 0xFFFFu);
    std::memcpy(payload.data() + payload.size() - sizeof(last), &last, sizeof(last));
    std::memcpy(payload.data(), &first, sizeof(first));

    const auto start = std::chrono::steady_clock::now();
    device.write_data(payload.data(), core, offset, payload.size());
    const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    const size_t words = size / sizeof(uint32_t);
    const double words_per_s = elapsed_s > 0.0 ? static_cast<double>(words) / elapsed_s : 0.0;
    std::cout << label << " " << core.str() << ": " << size << " bytes (" << words << " words) in " << elapsed_s
              << " s";
    if (words_per_s > 0.0) {
        std::cout << ", " << words_per_s << " words/s, 4 MiB would take "
                  << (static_cast<double>(4 * 1024 * 1024 / sizeof(uint32_t)) / words_per_s) << " s";
    }
    std::cout << std::endl;

    uint32_t read_first = 0;
    uint32_t read_last = 0;
    device.read_data(&read_first, core, offset, sizeof(read_first));
    device.read_data(&read_last, core, offset + size - sizeof(read_last), sizeof(read_last));
    EXPECT_EQ(read_first, first) << label << " first word";
    if (size > sizeof(uint32_t)) {
        EXPECT_EQ(read_last, last) << label << " last word";
    }
}

// The Mimir SMC leg is the control: it tells a slow Keraunos SRAM window from a slow transport.
TEST(EmuTTDevice, EtherChipletSramWriteRate) {
    SKIP_WITHOUT_SERVER(endpoint);
    const auto descriptor = package_descriptor();
    const PackageLayout& layout = descriptor->get_package_layout();
    if (!layout.ethernet_chiplet.has_value()) {
        GTEST_SKIP() << "The descriptor has no ethernet chiplet.";
    }
    ASSERT_FALSE(layout.ethernet_chiplet->cces.empty());
    const tt_xy_pair handle = layout.ethernet_chiplet->cces.front().core;
    const CoreCoord core = eth_core(handle);

    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    const uint64_t reset_flat =
        resolver.resolve(handle, CoreType::ETH, CCE_CTRL_RANGE + PF_CTRL_RESET, sizeof(uint64_t));
    const uint64_t uncore_before = read_flat(*device, reset_flat) & UNCORE_RELEASED;

    device->assert_risc_reset(core, RiscType::ALL_NEO_DMS);
    const uint64_t held = read_flat(*device, reset_flat);
    ASSERT_EQ(held & UNCORE_RELEASED, uncore_before);
    ASSERT_EQ(hart_mask(held), 0u);

    constexpr uint64_t PROBE_OFFSET = 0x1000;
    for (const size_t size : {size_t{4}, size_t{256}, size_t{4096}, size_t{65536}}) {
        time_sram_write(*device, core, "Keraunos CCE sram", PROBE_OFFSET, size);
        time_sram_write(*device, smc_core(layout.mimirs.front().smc), "Mimir SMC sram", SMC_SRAM_OFFSET, size);
    }
}

// Both DRAM handles of a Mimir reach that Mimir's GDDR, and each Mimir has its own.
TEST(EmuTTDevice, DramCoresDoNotAlias) {
    SKIP_WITHOUT_SERVER(endpoint);
    if (std::getenv("TT_UMD_EMU_DRAM") == nullptr) {
        GTEST_SKIP() << "GDDR needs training; set TT_UMD_EMU_DRAM=1 on a model whose bring-up trains it.";
    }
    const auto descriptor = package_descriptor();
    auto device = open_device(descriptor, *endpoint);
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    const PackageLayout& layout = descriptor->get_package_layout();
    constexpr uint64_t OFFSET = 0x800;

    for (const MimirInfo& mimir : layout.mimirs) {
        const uint32_t value = 0xAAAA1111 + mimir.instance;
        device->write_data(&value, dram_core(mimir.cce[0]), OFFSET, sizeof(value));
    }
    for (const MimirInfo& mimir : layout.mimirs) {
        const uint32_t expected = 0xAAAA1111 + mimir.instance;
        for (const tt_xy_pair& cce : mimir.cce) {
            uint32_t read_back = 0;
            device->read_data(&read_back, dram_core(cce), OFFSET, sizeof(read_back));
            EXPECT_EQ(read_back, expected) << dram_core(cce).str();
            const uint64_t flat = resolver.resolve(cce, CoreType::DRAM, OFFSET, sizeof(expected));
            EXPECT_EQ(read_flat32(*device, flat), expected) << dram_core(cce).str();
        }
    }
}

}  // namespace emu_tt_device_test
