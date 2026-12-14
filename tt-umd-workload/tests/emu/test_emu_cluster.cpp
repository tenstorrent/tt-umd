// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// A Cluster opened on a Grendel chiplet package at a live register endpoint: ChipType::SILICON with
// topology_discovery_options.io_device_type AXI or JTAG and topology_discovery_options.endpoint.
//
// Every test is skipped unless the environment names the endpoint; the variables are described in
// tests/test_utils/emu_endpoint_env.hpp. One Cluster serves the whole suite.
//
// The tests attach to a model that bring-up has already configured. They hold harts and never
// release one, and never hold a DRAM chiplet CCE's uncore: either leaves an emulated model unusable for
// later clients. Harts are released only with TT_UMD_EMU_INIT=1, against a register-map mock server.
// GDDR is accessed only with TT_UMD_EMU_DRAM=1.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "tests/test_utils/emu_endpoint_env.hpp"
#include "tt-umd-workload/chip/chip.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/package_layout.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt::umd;
using tt::ChipId;
using tt::CoordSystem;
using tt::CoreType;

// Named, not anonymous: a unity build merges the anonymous namespaces of a batch.
namespace emu_cluster_test {

// What UMD_THROW and UMD_ASSERT throw for error::RuntimeError.
using UmdRuntimeError = error::UmdException<error::RuntimeError>;

constexpr ChipId CHIP = 0;

// Core-local ranges of a CCE's SRAM (on a DRAM core) and control view, and offsets in the control view.
constexpr uint64_t DRAM_CCE_L1_RANGE = 0x20'0000'0000;
constexpr uint64_t CCE_CTRL_RANGE = 0x21'0000'0000;
constexpr uint64_t PF_CTRL_RESET = 0x20'0000;
// PF_CTRL_RESET: bit 0 is the uncore, bits 1..8 harts 0..7; 1 = released.
constexpr uint64_t UNCORE_RELEASED = 0x1;

// The DRAM chiplet SMC's SRAM in its config aperture.
constexpr uint64_t SMC_SRAM_OFFSET = 0x6'0000;

CoreCoord smc_core(tt_xy_pair handle) { return CoreCoord(handle, CoreType::SMC, CoordSystem::NOC0); }

CoreCoord dram_core(tt_xy_pair handle) { return CoreCoord(handle, CoreType::DRAM, CoordSystem::NOC0); }

CoreCoord eth_core(tt_xy_pair handle) { return CoreCoord(handle, CoreType::ETH, CoordSystem::NOC0); }

uint64_t hart_mask(uint64_t pf_ctrl_reset) { return (pf_ctrl_reset >> 1) & 0xFF; }

void expect_message_contains(const std::string& message, const std::string& part) {
    EXPECT_NE(message.find(part), std::string::npos) << "expected '" << part << "' in: " << message;
}

class EmuCluster : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        endpoint_ = test_utils::emu_endpoint_from_env(why_not_open_);
        if (!endpoint_.has_value()) {
            return;
        }
        descriptor_ = std::make_shared<SocArchDescriptor>(test_utils::emu_soc_descriptor_path());
        ClusterOptions options;
        options.chip_type = ChipType::SILICON;
        options.topology_discovery_options.io_device_type = test_utils::emu_transport_from_env();
        options.topology_discovery_options.endpoint = endpoint_;
        options.topology_discovery_options.soc_descriptor_path = test_utils::emu_soc_descriptor_path();
        try {
            cluster_ = std::make_unique<Cluster>(options);
        } catch (const std::exception& error) {
            why_not_open_ = error.what();
        }
    }

    static void TearDownTestSuite() {
        cluster_.reset();
        descriptor_.reset();
    }

    void SetUp() override {
        if (!endpoint_.has_value()) {
            GTEST_SKIP() << why_not_open_;
        }
        ASSERT_NE(cluster_, nullptr) << "The Cluster did not open: " << why_not_open_;
    }

    static const PackageLayout& layout() { return descriptor_->get_package_layout(); }

    // A register-map mock server, which has no harts to stall.
    static bool mock_server() { return !endpoint_->skip_init; }

    static uint64_t read_reg64(const CoreCoord& core, uint64_t address) {
        uint64_t value = 0;
        cluster_->read_from_device_reg(&value, CHIP, core, address, sizeof(value));
        return value;
    }

    // Reads the flat address itself: the device does not fold a LITERAL coordinate.
    static uint32_t read_flat32(uint64_t flat) {
        uint32_t value = 0;
        cluster_->read_from_device(
            &value, CHIP, CoreCoord(0, 0, CoreType::UNSPECIFIED, CoordSystem::LITERAL), flat, sizeof(value));
        return value;
    }

    // Writes one word through the core handle, reads it back the same way and at the flat address the
    // chiplet-local table gives for it.
    static void expect_word_round_trip(const CoreCoord& core, uint64_t address, uint32_t written) {
        static const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
        cluster_->write_to_device(&written, sizeof(written), CHIP, core, address);
        uint32_t read_back = 0;
        cluster_->read_from_device(&read_back, CHIP, core, address, sizeof(read_back));
        EXPECT_EQ(read_back, written) << core.str();
        const uint64_t flat = resolver.resolve(tt_xy_pair{core.x, core.y}, core.core_type, address, sizeof(written));
        EXPECT_EQ(read_flat32(flat), written) << core.str();
    }

    // Holds the harts of every ethernet chiplet CCE, so a write to its SRAM cannot land under running code.
    static void hold_ethernet_chiplet_harts() {
        if (!layout().ethernet_chiplet.has_value()) {
            return;
        }
        for (const EthernetChipletCce& cce : layout().ethernet_chiplet->cces) {
            cluster_->assert_risc_reset(CHIP, eth_core(cce.core), RiscType::ALL_NEO_DMS);
        }
    }

    // Releases the uncore of every DRAM chiplet CCE, as a firmware load does before it writes the CCE's
    // memory and reset vectors. The harts stay as they are.
    static void release_dram_chiplet_uncores() {
        for (const DramChipletInfo& dram_chiplet : layout().dram_chiplets) {
            for (const tt_xy_pair& cce : dram_chiplet.cce) {
                cluster_->deassert_risc_reset(CHIP, dram_core(cce), RiscType::NEO_DM_UNCORE, false);
            }
        }
    }

    inline static std::optional<EndpointDiscoveryOptions> endpoint_;
    inline static std::string why_not_open_;
    inline static std::shared_ptr<SocArchDescriptor> descriptor_;
    inline static std::unique_ptr<Cluster> cluster_;
};

TEST_F(EmuCluster, HasOneChipLaidOutByTheDescriptor) {
    EXPECT_EQ(cluster_->get_target_device_ids(), std::set<ChipId>{CHIP});
    EXPECT_EQ(cluster_->get_target_mmio_device_ids(), std::set<ChipId>{CHIP});
    EXPECT_TRUE(cluster_->get_target_remote_device_ids().empty());

    ClusterDescriptor* cluster_descriptor = cluster_->get_cluster_description();
    ASSERT_NE(cluster_descriptor, nullptr);
    EXPECT_EQ(cluster_descriptor->get_all_chips(), std::unordered_set<ChipId>{CHIP});
    EXPECT_TRUE(cluster_descriptor->is_chip_mmio_capable(CHIP));
    EXPECT_EQ(cluster_descriptor->get_arch(CHIP), tt::ARCH::QUASAR);
    EXPECT_EQ(cluster_descriptor->get_io_device_type(), test_utils::emu_transport_from_env());
    // A descriptor may list a chip with no links, so emptiness is counted over the chips.
    size_t ethernet_links = 0;
    for (const auto& [chip, connections] : cluster_descriptor->get_ethernet_connections()) {
        ethernet_links += connections.size();
    }
    for (const auto& [chip, connections] : cluster_descriptor->get_ethernet_connections_to_remote_devices()) {
        ethernet_links += connections.size();
    }
    EXPECT_EQ(ethernet_links, 0u);

    // The one chip holds every chiplet's cores.
    const SocDescriptor& soc_descriptor = cluster_->get_soc_descriptor(CHIP);
    EXPECT_EQ(soc_descriptor.get_arch(), tt::ARCH::QUASAR);
    EXPECT_EQ(soc_descriptor.get_cores(CoreType::SMC).size(), layout().dram_chiplets.size());
    EXPECT_EQ(soc_descriptor.get_cores(CoreType::DRAM).size(), 2 * layout().dram_chiplets.size());
    const size_t eth_cces = layout().ethernet_chiplet.has_value() ? layout().ethernet_chiplet->cces.size() : 0;
    EXPECT_EQ(soc_descriptor.get_cores(CoreType::ETH).size(), eth_cces);
    EXPECT_TRUE(soc_descriptor.get_cores(CoreType::TENSIX).empty());

    Chip* chip = cluster_->get_chip(CHIP);
    ASSERT_NE(chip, nullptr);
    EXPECT_TRUE(chip->is_mmio_capable());
    TTDevice* device = cluster_->get_tt_device(CHIP);
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(device->get_arch(), tt::ARCH::QUASAR);
    EXPECT_EQ(chip->get_tt_device(), device);
}

TEST_F(EmuCluster, ReadsAndWritesEveryCoreType) {
    hold_ethernet_chiplet_harts();
    release_dram_chiplet_uncores();
    constexpr uint64_t OFFSET = 0x900;
    const bool gddr = std::getenv("TT_UMD_EMU_DRAM") != nullptr;

    uint32_t value = 0xC1A50000;
    for (const DramChipletInfo& dram_chiplet : layout().dram_chiplets) {
        expect_word_round_trip(smc_core(dram_chiplet.smc), SMC_SRAM_OFFSET + OFFSET, value++);
        for (const tt_xy_pair& cce : dram_chiplet.cce) {
            expect_word_round_trip(dram_core(cce), DRAM_CCE_L1_RANGE + OFFSET, value++);
        }
        if (gddr) {
            expect_word_round_trip(dram_core(dram_chiplet.cce[0]), OFFSET, value++);
        }
    }
    if (layout().ethernet_chiplet.has_value()) {
        for (const EthernetChipletCce& cce : layout().ethernet_chiplet->cces) {
            expect_word_round_trip(eth_core(cce.core), OFFSET, value++);
        }
    }

    // A register access: the reset vector of hart 0 is one 64-bit register in the CCE's control view.
    std::vector<CoreCoord> cces = {dram_core(layout().dram_chiplets.front().cce[0])};
    if (layout().ethernet_chiplet.has_value()) {
        cces.push_back(eth_core(layout().ethernet_chiplet->cces.front().core));
    }
    uint64_t vector = 0x23'4500;
    for (const CoreCoord& cce : cces) {
        vector += 0x1000;
        cluster_->write_to_device_reg(&vector, sizeof(vector), CHIP, cce, CCE_CTRL_RANGE);
        EXPECT_EQ(read_reg64(cce, CCE_CTRL_RANGE), vector) << cce.str();
    }
}

TEST_F(EmuCluster, ResetsACce) {
    // A DRAM chiplet CCE: releasing the uncore leaves the harts, and holding one hart leaves the uncore.
    for (const DramChipletInfo& dram_chiplet : layout().dram_chiplets) {
        for (const tt_xy_pair& cce : dram_chiplet.cce) {
            const CoreCoord core = dram_core(cce);
            const uint64_t harts_before = hart_mask(read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET));

            cluster_->deassert_risc_reset(CHIP, core, RiscType::NEO_DM_UNCORE, false);
            uint64_t reset = read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET);
            EXPECT_EQ(reset & UNCORE_RELEASED, UNCORE_RELEASED) << core.str();
            EXPECT_EQ(hart_mask(reset), harts_before) << core.str();

            cluster_->assert_risc_reset(CHIP, core, RiscType::DM0);
            reset = read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET);
            EXPECT_EQ(reset & UNCORE_RELEASED, UNCORE_RELEASED) << core.str();
            EXPECT_EQ(hart_mask(reset), harts_before & ~uint64_t{1}) << core.str();
            const RiscType state = cluster_->get_risc_reset_state(CHIP, core);
            EXPECT_NE(state & RiscType::DM0, RiscType::NONE) << core.str();
            EXPECT_EQ(state & RiscType::NEO_DM_UNCORE, RiscType::NONE) << core.str();

            if (mock_server()) {
                cluster_->deassert_risc_reset(CHIP, core, RiscType::ALL_NEO_DMS, false);
                EXPECT_EQ(hart_mask(read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET)), 0xFFu) << core.str();
                cluster_->assert_risc_reset(CHIP, core, RiscType::ALL_NEO_DMS);
                EXPECT_EQ(hart_mask(read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET)), 0u) << core.str();
            }
        }
    }

    // An ethernet chiplet CCE: a reset call moves the harts and never the uncore, which bring-up owns.
    if (!layout().ethernet_chiplet.has_value()) {
        return;
    }
    for (const EthernetChipletCce& cce : layout().ethernet_chiplet->cces) {
        const CoreCoord core = eth_core(cce.core);
        const uint64_t uncore_before = read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET) & UNCORE_RELEASED;

        cluster_->assert_risc_reset(CHIP, core, RiscType::ALL_NEO_DMS);
        const uint64_t held = read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET);
        EXPECT_EQ(held & UNCORE_RELEASED, uncore_before) << core.str();
        EXPECT_EQ(hart_mask(held), 0u) << core.str();
        EXPECT_EQ(cluster_->get_risc_reset_state(CHIP, core) & RiscType::ALL_NEO_DMS, RiscType::ALL_NEO_DMS)
            << core.str();

        if (mock_server()) {
            cluster_->deassert_risc_reset(CHIP, core, RiscType::ALL_NEO_DMS, false);
            const uint64_t released = read_reg64(core, CCE_CTRL_RANGE + PF_CTRL_RESET);
            EXPECT_EQ(released & UNCORE_RELEASED, uncore_before) << core.str();
            EXPECT_EQ(hart_mask(released), 0xFFu) << core.str();
        }
    }
}

TEST_F(EmuCluster, RefusesRefreshClusterDescription) {
    try {
        cluster_->refresh_cluster_description();
        ADD_FAILURE() << "refresh_cluster_description() did not throw.";
    } catch (const UmdRuntimeError& error) {
        expect_message_contains(error.what(), "refresh_cluster_description()");
        expect_message_contains(error.what(), "register endpoint");
    }
    // The descriptor the cluster was opened with stays in place.
    EXPECT_EQ(cluster_->get_cluster_description()->get_all_chips(), std::unordered_set<ChipId>{CHIP});
}

// The Cluster calls of a tt-metal run that the other tests do not make. The device model of an
// endpoint cluster has no host memory, DMA engine, I/O window or firmware telemetry, so each call
// either works without them, does nothing, or is refused with a RuntimeError.
TEST_F(EmuCluster, ServesEveryClusterCallOfAHostRuntime) {
    hold_ethernet_chiplet_harts();
    release_dram_chiplet_uncores();
    const CoreCoord dram_chiplet_cce = dram_core(layout().dram_chiplets.front().cce[0]);

    // Barriers are words in core memory: a CCE's SRAM here, as on a DRAM core an address outside the
    // CCE ranges is GDDR, which needs training.
    BarrierAddressParams barriers;
    barriers.tensix_l1_barrier_base = 0xA00;
    barriers.eth_l1_barrier_base = 0xA00;
    barriers.dram_barrier_base = DRAM_CCE_L1_RANGE + 0xA00;
    cluster_->set_barrier_address_params(barriers);

    cluster_->start_device(DeviceParams{});

    cluster_->l1_membar(CHIP);
    cluster_->dram_membar(CHIP);
    cluster_->dram_membar(CHIP, std::unordered_set<uint32_t>{0}, 1);
    cluster_->dram_membar(CHIP, std::unordered_set<CoreCoord>{dram_chiplet_cce});
    uint32_t barrier = 0;
    cluster_->read_from_device(&barrier, CHIP, dram_chiplet_cce, barriers.dram_barrier_base, sizeof(barrier));
    EXPECT_EQ(barrier, static_cast<uint32_t>(MemBarFlag::RESET));
    if (layout().ethernet_chiplet.has_value()) {
        const CoreCoord cce = eth_core(layout().ethernet_chiplet->cces.front().core);
        cluster_->l1_membar(CHIP, {cce});
        cluster_->read_from_device(&barrier, CHIP, cce, barriers.eth_l1_barrier_base, sizeof(barrier));
        EXPECT_EQ(barrier, static_cast<uint32_t>(MemBarFlag::RESET));
    }

    cluster_->wait_for_non_mmio_flush();
    cluster_->wait_for_non_mmio_flush(CHIP);
    cluster_->advance_device_execution(CHIP);
    cluster_->configure_active_ethernet_cores_for_mmio_device(CHIP, {});
    EXPECT_FALSE(cluster_->get_ethernet_firmware_version().has_value());

    // No host memory: the queries report none, and a transfer moves nothing.
    EXPECT_EQ(cluster_->get_num_host_channels(CHIP), 0u);
    EXPECT_EQ(cluster_->get_host_channel_size(CHIP, 0), 0u);
    EXPECT_EQ(cluster_->host_dma_address(0, CHIP, 0), nullptr);
    EXPECT_EQ(cluster_->get_sysmem_window_noc_base(CHIP), 0u);
    const uint32_t to_sysmem = 0x12345678;
    cluster_->write_to_sysmem(&to_sysmem, sizeof(to_sysmem), 0, 0, CHIP);
    uint32_t from_sysmem = 0xFEEDFACE;
    cluster_->read_from_sysmem(&from_sysmem, 0, 0, sizeof(from_sysmem), CHIP);
    EXPECT_EQ(from_sysmem, 0xFEEDFACE);

    // No DMA engine.
    uint32_t word = 0;
    try {
        cluster_->dma_write_to_device(&word, sizeof(word), CHIP, dram_chiplet_cce, DRAM_CCE_L1_RANGE + 0xB00);
        ADD_FAILURE() << "dma_write_to_device() did not throw.";
    } catch (const UmdRuntimeError& error) {
        expect_message_contains(error.what(), "dma_write_to_device()");
    }
    try {
        cluster_->dma_read_from_device(&word, sizeof(word), CHIP, dram_chiplet_cce, DRAM_CCE_L1_RANGE + 0xB00);
        ADD_FAILURE() << "dma_read_from_device() did not throw.";
    } catch (const UmdRuntimeError& error) {
        expect_message_contains(error.what(), "dma_read_from_device()");
    }

    // No multicast.
    try {
        cluster_->noc_multicast_write(
            &word, sizeof(word), CHIP, dram_chiplet_cce, dram_chiplet_cce, DRAM_CCE_L1_RANGE + 0xB00);
        ADD_FAILURE() << "noc_multicast_write() did not throw.";
    } catch (const UmdRuntimeError& error) {
        expect_message_contains(error.what(), "noc_multicast_write()");
        expect_message_contains(error.what(), "write each core with write_to_device()");
    }

    // The cluster-wide soft reset covers Tensix cores, and a chiplet package has none.
    const uint64_t reset_before = read_reg64(dram_chiplet_cce, CCE_CTRL_RANGE + PF_CTRL_RESET);
    cluster_->assert_risc_reset();
    cluster_->deassert_risc_reset();
    EXPECT_EQ(read_reg64(dram_chiplet_cce, CCE_CTRL_RANGE + PF_CTRL_RESET), reset_before);

    cluster_->close_device();
    // Closing detaches nothing: the cluster still reaches the package.
    expect_word_round_trip(smc_core(layout().dram_chiplets.front().smc), SMC_SRAM_OFFSET + 0xB00, 0xC105ED00);
}

}  // namespace emu_cluster_test
