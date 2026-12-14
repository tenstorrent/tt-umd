// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// This file holds Cluster specific API examples.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "tests/test_utils/device_test_utils.hpp"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/package_layout.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt::umd;

TEST(TestSocDescriptor, SocDescriptorSerialize) {
    std::unique_ptr<Cluster> umd_cluster = test_utils::make_default_test_cluster();

    for (auto chip_id : umd_cluster->get_target_device_ids()) {
        const SocDescriptor& soc_descriptor = umd_cluster->get_soc_descriptor(chip_id);

        std::filesystem::path file_path = soc_descriptor.serialize_to_file();
        SocDescriptor soc(
            std::make_shared<SocArchDescriptor>(file_path.string()),
            {.noc_translation_enabled = soc_descriptor.get_noc_translation_enabled(),
             .harvesting_masks = soc_descriptor.get_harvesting_masks()});
    }
}

TEST(TestSocDescriptor, LiteralCoordSystem) {
    std::unique_ptr<Cluster> umd_cluster = test_utils::make_default_test_cluster();

    for (auto chip_id : umd_cluster->get_target_device_ids()) {
        const SocDescriptor& soc_descriptor = umd_cluster->get_soc_descriptor(chip_id);

        CoreCoord dram = soc_descriptor.get_cores(tt::CoreType::DRAM, tt::CoordSystem::LOGICAL).front();
        CoreCoord literal_dram = CoreCoord(dram.x, dram.y);
        tt::xy_pair literal_dram_pair = tt::xy_pair(dram.x, dram.y);

        // Literal CoreCoords should pass through with no coordinate changes, on either NOC.
        for (const NocId noc_id : {NocId::NOC0, NocId::NOC1}) {
            EXPECT_EQ(literal_dram_pair, soc_descriptor.translate_chip_coord_to_translated(literal_dram, noc_id));
            EXPECT_EQ(literal_dram, soc_descriptor.translate_chip_coord_to_translated_coord(literal_dram, noc_id));
        }

        // CoreCoords cannot be translated to LITERAL through CooridinateManager.
        EXPECT_ANY_THROW(soc_descriptor.translate_coord_to(dram, tt::CoordSystem::LITERAL));
        // LITERAL core coords are not persisted in CooridinateManager data structures.
        EXPECT_ANY_THROW(soc_descriptor.get_coord_at(literal_dram_pair, tt::CoordSystem::LITERAL));
        // You cannot translate from LITERAL coordinates because they are ambiguous.
        EXPECT_ANY_THROW(soc_descriptor.translate_coord_to(literal_dram, tt::CoordSystem::NOC0));
        EXPECT_ANY_THROW(
            soc_descriptor.translate_coord_to(literal_dram_pair, tt::CoordSystem::LITERAL, tt::CoordSystem::NOC0));
    }
}

// The Grendel chiplet package descriptors. These tests need no device: they only exercise the descriptor.

TEST(TestSocDescriptor, DramChipletDescriptorEnumeratesDramAndSmcCores) {
    SocDescriptor soc_descriptor(std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mimir_1x1.yaml")));

    EXPECT_EQ(soc_descriptor.get_arch_descriptor().get_arch(), tt::ARCH::QUASAR);

    // The DRAM chiplet's two CCEs are the two entries of its DRAM channel.
    EXPECT_EQ(soc_descriptor.get_cores(tt::CoreType::DRAM).size(), 2);

    const std::vector<CoreCoord> smc_cores = soc_descriptor.get_cores(tt::CoreType::SMC);
    EXPECT_EQ(smc_cores, soc_descriptor.get_cores(tt::CoreType::ARC));
    ASSERT_EQ(smc_cores.size(), 1);
    EXPECT_EQ(smc_cores.front().x, 0);
    EXPECT_EQ(smc_cores.front().y, 1);
    EXPECT_EQ(smc_cores.front().core_type, tt::CoreType::ARC);
    EXPECT_EQ(tt::to_str(smc_cores.front().core_type), "ARC");

    EXPECT_TRUE(soc_descriptor.get_cores(tt::CoreType::TENSIX).empty());
    EXPECT_TRUE(soc_descriptor.get_cores(tt::CoreType::ETH).empty());

    EXPECT_TRUE(soc_descriptor.get_harvested_cores(tt::CoreType::SMC).empty());
    EXPECT_EQ(soc_descriptor.get_grid_size(tt::CoreType::SMC), soc_descriptor.get_grid_size(tt::CoreType::ARC));
    EXPECT_EQ(soc_descriptor.get_grid_size(tt::CoreType::SMC), tt_xy_pair(1, 1));

    EXPECT_EQ(soc_descriptor.get_coord_at(tt_xy_pair(0, 1), tt::CoordSystem::NOC0).core_type, tt::CoreType::SMC);

    EXPECT_EQ(soc_descriptor.get_all_cores().size(), 3);
}

TEST(TestSocDescriptor, SmcCoresSurviveSerializationRoundTrip) {
    SocDescriptor soc_descriptor(std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mimir_1x1.yaml")));

    const std::string serialized = soc_descriptor.serialize();
    EXPECT_NE(serialized.find("\narc:"), std::string::npos) << serialized;
    EXPECT_EQ(serialized.find("smc:"), std::string::npos) << serialized;

    std::filesystem::path file_path = soc_descriptor.serialize_to_file();
    SocDescriptor reloaded(std::make_shared<SocArchDescriptor>(file_path.string()));

    EXPECT_EQ(reloaded.get_cores(tt::CoreType::SMC), soc_descriptor.get_cores(tt::CoreType::SMC));
    EXPECT_EQ(reloaded.get_cores(tt::CoreType::SMC).front(), CoreCoord(0, 1, tt::CoreType::SMC, tt::CoordSystem::NOC0));
}

TEST(TestSocDescriptor, DualDramChipletPackageEnumeratesOnlyManagementCores) {
    SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mimir_2x_package.yaml")));

    EXPECT_EQ(soc_descriptor.get_arch_descriptor().get_arch(), tt::ARCH::QUASAR);
    EXPECT_EQ(soc_descriptor.get_num_dram_channels(), 2);
    EXPECT_EQ(soc_descriptor.get_cores(tt::CoreType::DRAM).size(), 4);

    const std::vector<CoreCoord> smc_cores = soc_descriptor.get_cores(tt::CoreType::SMC, tt::CoordSystem::NOC0);
    ASSERT_EQ(smc_cores.size(), 2);
    EXPECT_EQ(smc_cores[0], CoreCoord(0, 1, tt::CoreType::SMC, tt::CoordSystem::NOC0));
    EXPECT_EQ(smc_cores[1], CoreCoord(1, 1, tt::CoreType::SMC, tt::CoordSystem::NOC0));
    EXPECT_EQ(soc_descriptor.get_cores(tt::CoreType::ARC, tt::CoordSystem::NOC0), smc_cores);

    for (uint32_t channel = 0; channel < 2; ++channel) {
        for (uint32_t location = 0; location < 2; ++location) {
            const CoreCoord logical =
                soc_descriptor.get_dram_core_for_channel(channel, location, tt::CoordSystem::LOGICAL);
            EXPECT_EQ(logical.x, channel);
            EXPECT_EQ(logical.y, location);
        }
    }

    EXPECT_TRUE(soc_descriptor.get_cores(tt::CoreType::TENSIX).empty());
    EXPECT_TRUE(soc_descriptor.get_cores(tt::CoreType::ETH).empty());
    EXPECT_EQ(soc_descriptor.get_all_cores().size(), 6);
}

TEST(TestSocDescriptor, PackageEtherChipletSurvivesSerialization) {
    SocDescriptor soc_descriptor(std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mmk.yaml")));
    const SocArchDescriptor& arch = soc_descriptor.get_arch_descriptor();
    ASSERT_EQ(arch.get_package_name(), std::optional<std::string>("mmk"));
    ASSERT_EQ(soc_descriptor.get_cores(tt::CoreType::ETH).size(), 8u);

    const std::filesystem::path file_path = soc_descriptor.serialize_to_file();
    SocDescriptor reloaded(std::make_shared<SocArchDescriptor>(file_path.string()));
    const SocArchDescriptor& reloaded_arch = reloaded.get_arch_descriptor();

    EXPECT_EQ(reloaded_arch.get_package_name(), arch.get_package_name());
    EXPECT_EQ(reloaded_arch.get_eth_cores(), arch.get_eth_cores());

    const PackageLayout& layout = arch.get_package_layout();
    const PackageLayout& reloaded_layout = reloaded_arch.get_package_layout();
    ASSERT_EQ(reloaded_layout.dram_chiplets.size(), layout.dram_chiplets.size());
    for (size_t m = 0; m < layout.dram_chiplets.size(); ++m) {
        EXPECT_EQ(reloaded_layout.dram_chiplets[m].instance, layout.dram_chiplets[m].instance);
        EXPECT_EQ(reloaded_layout.dram_chiplets[m].dram_channel, layout.dram_chiplets[m].dram_channel);
        EXPECT_EQ(reloaded_layout.dram_chiplets[m].smc, layout.dram_chiplets[m].smc);
        EXPECT_EQ(reloaded_layout.dram_chiplets[m].cce, layout.dram_chiplets[m].cce);
        ASSERT_EQ(reloaded_layout.dram_chiplets[m].links.size(), layout.dram_chiplets[m].links.size());
        for (size_t i = 0; i < layout.dram_chiplets[m].links.size(); ++i) {
            EXPECT_EQ(reloaded_layout.dram_chiplets[m].links[i].d2d, layout.dram_chiplets[m].links[i].d2d);
            EXPECT_EQ(reloaded_layout.dram_chiplets[m].links[i].peer, layout.dram_chiplets[m].links[i].peer);
            EXPECT_EQ(
                reloaded_layout.dram_chiplets[m].links[i].peer_instance,
                layout.dram_chiplets[m].links[i].peer_instance);
            EXPECT_EQ(reloaded_layout.dram_chiplets[m].links[i].peer_d2d, layout.dram_chiplets[m].links[i].peer_d2d);
        }
    }
    ASSERT_TRUE(layout.ethernet_chiplet.has_value());
    ASSERT_TRUE(reloaded_layout.ethernet_chiplet.has_value());
    ASSERT_EQ(reloaded_layout.ethernet_chiplet->cces.size(), layout.ethernet_chiplet->cces.size());
    for (size_t i = 0; i < layout.ethernet_chiplet->cces.size(); ++i) {
        EXPECT_EQ(reloaded_layout.ethernet_chiplet->cces[i].core, layout.ethernet_chiplet->cces[i].core);
        EXPECT_EQ(reloaded_layout.ethernet_chiplet->cces[i].hsio, layout.ethernet_chiplet->cces[i].hsio);
        EXPECT_EQ(reloaded_layout.ethernet_chiplet->cces[i].cce, layout.ethernet_chiplet->cces[i].cce);
    }
}

TEST(TestSocDescriptor, DescriptorWithoutPackageSerializesNoPackageKey) {
    SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml")));
    EXPECT_EQ(soc_descriptor.serialize().find("package"), std::string::npos);
}
