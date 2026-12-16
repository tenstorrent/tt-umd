// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd-utils/internal/disjoint_set.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/cluster_description.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "utils.hpp"

using namespace tt;
using namespace tt::umd;

size_t count_connections(
    const std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>>&
        connections) {
    size_t count = 0;
    for (const auto& [_, channels] : connections) {
        count += channels.size();
    }
    return count;
}

class TEST_FApiClusterDescriptorOfflineTestSetEnv : public ::testing::Test {
protected:
    void TearDown() override {
        // Always unset the environment variable after each test to avoid contamination.
        if (unsetenv(utils::TT_VISIBLE_DEVICES_ENV.data()) != 0) {
            FAIL() << "Failed to unset environment variable.";
        }
    }
};

TEST(ApiClusterDescriptorOfflineTest, TestAllOfflineClusterDescriptors) {
    for (const std::string& cluster_desc_yaml : test_utils::get_all_cluster_descs()) {
        std::cout << "Testing " << cluster_desc_yaml << std::endl;
        std::unique_ptr<ClusterDescriptor> cluster_desc = ClusterDescriptor::create_from_yaml(cluster_desc_yaml);

        std::unordered_set<ChipId> all_chips = cluster_desc->get_all_chips();
        std::unordered_map<ChipId, EthCoord> eth_chip_coords = cluster_desc->get_chip_locations();

        std::unordered_map<ChipId, std::unordered_set<ChipId>> chips_grouped_by_closest_mmio =
            cluster_desc->get_chips_grouped_by_closest_mmio();

        // Check that cluster_id is always the same for the same cluster.
        // Cluster id takes the value of the smallest chip_id in the cluster.
        for (auto const& [chip, coord] : eth_chip_coords) {
            if (cluster_desc_yaml != test_utils::get_cluster_desc_path("wormhole_2xN300_unconnected.yaml")) {
                EXPECT_EQ(coord.cluster_id, 0);
            } else {
                EXPECT_TRUE(coord.cluster_id == 0 || coord.cluster_id == 2);
            }
        }
    }
}

TEST(ApiClusterDescriptorOfflineTest, TestAllOfflineClusterDescriptorsContent) {
    for (const std::string& cluster_desc_yaml : test_utils::get_all_cluster_descs()) {
        std::cout << "Testing " << cluster_desc_yaml << std::endl;

        // Load file content.
        std::ifstream fdesc(cluster_desc_yaml);
        EXPECT_FALSE(fdesc.fail());
        std::stringstream buffer;
        buffer << fdesc.rdbuf();
        fdesc.close();
        std::string file_content = buffer.str();

        std::unique_ptr<ClusterDescriptor> cluster_desc = ClusterDescriptor::create_from_yaml_content(file_content);

        std::unordered_set<ChipId> all_chips = cluster_desc->get_all_chips();
        std::unordered_map<ChipId, EthCoord> eth_chip_coords = cluster_desc->get_chip_locations();

        std::unordered_map<ChipId, std::unordered_set<ChipId>> chips_grouped_by_closest_mmio =
            cluster_desc->get_chips_grouped_by_closest_mmio();

        // Check that cluster_id is always the same for the same cluster.
        // Cluster id takes the value of the smallest chip_id in the cluster.
        for (auto const& [chip, coord] : eth_chip_coords) {
            if (cluster_desc_yaml != test_utils::get_cluster_desc_path("wormhole_2xN300_unconnected.yaml")) {
                EXPECT_EQ(coord.cluster_id, 0);
            } else {
                EXPECT_TRUE(coord.cluster_id == 0 || coord.cluster_id == 2);
            }
        }
    }
}

TEST(ApiClusterDescriptorOfflineTest, SeparateClusters) {
    std::unique_ptr<ClusterDescriptor> cluster_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("wormhole_2xN300_unconnected.yaml"));

    auto all_chips = cluster_desc->get_all_chips();
    utils::DisjointSet<ChipId> chip_clusters;
    for (auto chip : all_chips) {
        chip_clusters.add_item(chip);
    }

    // Merge into clusters of chips.
    for (const auto& connection : cluster_desc->get_ethernet_connections()) {
        ChipId chip = connection.first;
        for (auto [channel, remote_chip_and_channel] : connection.second) {
            ChipId remote_chip = std::get<0>(remote_chip_and_channel);
            chip_clusters.merge(chip, remote_chip);
        }
    }

    // Print out the number of resulting clusters.
    std::cout << "Detected " << chip_clusters.get_num_sets() << " separate clusters." << std::endl;

    // Check that get_closes_mmio_capable_chip works.
    for (auto chip : all_chips) {
        ChipId closest_mmio_chip = cluster_desc->get_closest_mmio_capable_chip(chip);
        EXPECT_TRUE(chip_clusters.are_same_set(chip, closest_mmio_chip));
    }
}

TEST_F(TEST_FApiClusterDescriptorOfflineTestSetEnv, ConstrainedTopology) {
    std::unique_ptr<ClusterDescriptor> cluster_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("t3k_cluster_desc.yaml"));

    // Lambda which counts of unique chip links.
    auto count_unique_chip_connections =
        [](const std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>>&
               connections) {
            std::unordered_set<int> unique_connections;
            for (const auto& [chip, channels] : connections) {
                for (const auto& [channel, remote_chip_and_channel] : channels) {
                    auto [remote_chip, remote_channel] = remote_chip_and_channel;
                    if (chip > remote_chip) {
                        // One int is calculated from two ints, so that we don't have to define a hash function for a
                        // pair<int, int>.
                        unique_connections.insert(chip * 1000 + remote_chip);
                    } else {
                        unique_connections.insert(remote_chip * 1000 + chip);
                    }
                }
            }
            return unique_connections.size();
        };

    // Check the original cluster descriptor, just so we know what we're starting with.
    EXPECT_EQ(cluster_desc->get_chips_with_mmio().size(), 4);
    EXPECT_EQ(cluster_desc->get_all_chips().size(), 8);
    EXPECT_EQ(count_connections(cluster_desc->get_ethernet_connections()), 40);
    EXPECT_EQ(count_unique_chip_connections(cluster_desc->get_ethernet_connections()), 10);
    EXPECT_EQ(cluster_desc->get_chips_grouped_by_closest_mmio().size(), 4);
    EXPECT_EQ(cluster_desc->get_chips_grouped_by_closest_mmio().at(0).size(), 2);
    EXPECT_EQ(cluster_desc->get_chips_grouped_by_closest_mmio().at(1).size(), 2);
    EXPECT_EQ(cluster_desc->get_chip_locations().size(), 8);

    // Create with just two PCI chips.
    std::unique_ptr<ClusterDescriptor> constrained_cluster_desc =
        cluster_desc->create_constrained_cluster_descriptor(cluster_desc.get(), {0, 1});

    EXPECT_EQ(constrained_cluster_desc->get_chips_with_mmio().size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_all_chips().size(), 4);
    // There are two ethernet connections between the two chips, and each is reported 2 times.
    EXPECT_EQ(count_connections(constrained_cluster_desc->get_ethernet_connections()), 16);
    // However we only have 2 chips that are connected, which is 1 edge.
    EXPECT_EQ(count_unique_chip_connections(constrained_cluster_desc->get_ethernet_connections()), 4);
    EXPECT_EQ(constrained_cluster_desc->get_chips_grouped_by_closest_mmio().size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_chips_grouped_by_closest_mmio().at(0).size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_chips_grouped_by_closest_mmio().at(1).size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_chip_locations().size(), 4);
    // This is not serialized into yaml, but we'd expect it to also be constrained.
    EXPECT_EQ(constrained_cluster_desc->get_chip_unique_ids().size(), 4);
}

TEST(ApiClusterDescriptorOfflineTest, ConstrainedTopologyTTVisibleDevices) {
    std::unique_ptr<ClusterDescriptor> cluster_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("t3k_cluster_desc.yaml"));

    // Lambda which counts of unique chip links.
    auto count_unique_chip_connections =
        [](const std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>>&
               connections) {
            std::unordered_set<int> unique_connections;
            for (const auto& [chip, channels] : connections) {
                for (const auto& [channel, remote_chip_and_channel] : channels) {
                    auto [remote_chip, remote_channel] = remote_chip_and_channel;
                    if (chip > remote_chip) {
                        // One int is calculated from two ints, so that we don't have to define a hash function for a
                        // pair<int, int>.
                        unique_connections.insert(chip * 1000 + remote_chip);
                    } else {
                        unique_connections.insert(remote_chip * 1000 + chip);
                    }
                }
            }
            return unique_connections.size();
        };

    // Check the original cluster descriptor, just so we know what we're starting with.
    EXPECT_EQ(cluster_desc->get_chips_with_mmio().size(), 4);
    EXPECT_EQ(cluster_desc->get_all_chips().size(), 8);
    EXPECT_EQ(count_connections(cluster_desc->get_ethernet_connections()), 40);
    EXPECT_EQ(count_unique_chip_connections(cluster_desc->get_ethernet_connections()), 10);
    EXPECT_EQ(cluster_desc->get_chips_grouped_by_closest_mmio().size(), 4);
    EXPECT_EQ(cluster_desc->get_chips_grouped_by_closest_mmio().at(0).size(), 2);
    EXPECT_EQ(cluster_desc->get_chips_grouped_by_closest_mmio().at(1).size(), 2);
    EXPECT_EQ(cluster_desc->get_chip_locations().size(), 8);

    // Create with just two PCI chips.
    std::unique_ptr<ClusterDescriptor> constrained_cluster_desc =
        cluster_desc->create_constrained_cluster_descriptor(cluster_desc.get(), {0, 1});

    EXPECT_EQ(constrained_cluster_desc->get_chips_with_mmio().size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_all_chips().size(), 4);
    // There are two ethernet connections between the two chips, and each is reported 2 times.
    EXPECT_EQ(count_connections(constrained_cluster_desc->get_ethernet_connections()), 16);
    // However we only have 2 chips that are connected, which is 1 edge.
    EXPECT_EQ(count_unique_chip_connections(constrained_cluster_desc->get_ethernet_connections()), 4);
    EXPECT_EQ(constrained_cluster_desc->get_chips_grouped_by_closest_mmio().size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_chips_grouped_by_closest_mmio().at(0).size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_chips_grouped_by_closest_mmio().at(1).size(), 2);
    EXPECT_EQ(constrained_cluster_desc->get_chip_locations().size(), 4);
    // This is not serialized into yaml, but we'd expect it to also be constrained.
    EXPECT_EQ(constrained_cluster_desc->get_chip_unique_ids().size(), 4);
}

TEST_F(TEST_FApiClusterDescriptorOfflineTestSetEnv, NoBoardExpansion) {
    // Load the 6u cluster descriptor (Galaxy-style with many chips per board).
    std::unique_ptr<ClusterDescriptor> cluster_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("6u_cluster_desc.yaml"));
    ASSERT_NE(cluster_desc, nullptr) << "Failed to load cluster descriptor";

    // Test 1: With explicit target_chip_ids, should NOT expand to include all chips on the same boards.
    std::unordered_set<ChipId> target_chips = {0, 1, 2, 3};
    std::unique_ptr<ClusterDescriptor> constrained_desc =
        ClusterDescriptor::create_constrained_cluster_descriptor(cluster_desc.get(), target_chips);

    ASSERT_NE(constrained_desc, nullptr);
    std::unordered_set<ChipId> constrained_chips = constrained_desc->get_all_chips();

    // Should have exactly the specified chips, not all chips on the same board.
    EXPECT_EQ(constrained_chips.size(), target_chips.size())
        << "Should have exactly " << target_chips.size() << " chips, not all chips on the same board";

    // Verify only target chips are present.
    for (ChipId chip : constrained_chips) {
        EXPECT_TRUE(target_chips.count(chip) > 0) << "Chip " << chip << " should not be included (not in target_chips)";
    }

    for (ChipId chip : target_chips) {
        EXPECT_TRUE(constrained_chips.count(chip) > 0) << "Target chip " << chip << " should be included";
    }

    // Test 2: With TT_VISIBLE_DEVICES, should NOT expand to include all chips on the same boards.
    // When filtering, chip IDs are remapped to 0-based consecutive indices (silicon behavior).
    std::string tt_visible_devices_value = "0,15,20,10,2,9,17,29,5,26,12,8,21,7,31,22";
    if (setenv(utils::TT_VISIBLE_DEVICES_ENV.data(), tt_visible_devices_value.c_str(), 1) != 0) {
        ASSERT_TRUE(false) << "Failed to set TT_VISIBLE_DEVICES environment variable.";
    }

    constexpr size_t expected_chip_count = 16;
    std::unique_ptr<ClusterDescriptor> constrained_desc_tt =
        ClusterDescriptor::create_constrained_cluster_descriptor(cluster_desc.get(), {});

    ASSERT_NE(constrained_desc_tt, nullptr);
    std::unordered_set<ChipId> constrained_chips_tt = constrained_desc_tt->get_all_chips();

    // Should have exactly the chips specified in TT_VISIBLE_DEVICES (16 chips), not all 32.
    // Chip IDs are remapped to 0-based consecutive indices (0..15).
    EXPECT_EQ(constrained_chips_tt.size(), expected_chip_count)
        << "Expected exactly " << expected_chip_count << " chips from TT_VISIBLE_DEVICES, but got "
        << constrained_chips_tt.size();

    // Verify we have 0-based consecutive chip IDs (0, 1, 2, ..., 15).
    for (ChipId chip = 0; chip < expected_chip_count; chip++) {
        EXPECT_TRUE(constrained_chips_tt.count(chip) > 0)
            << "Expected remapped chip " << chip << " not found in constrained descriptor";
    }
}

TEST(ApiClusterDescriptorOfflineTest, RemoteEthernetConnectionsPreservedWhenConstrained) {
    // Load descriptor that has ethernet_connections_to_remote_devices (N300 with remote links).
    std::string cluster_desc_path = test_utils::get_cluster_desc_path("wormhole_N300_with_remote_connections.yaml");
    std::unique_ptr<ClusterDescriptor> full_desc = ClusterDescriptor::create_from_yaml(cluster_desc_path);
    ASSERT_NE(full_desc, nullptr);

    const auto& full_remote = full_desc->get_ethernet_connections_to_remote_devices();
    ASSERT_FALSE(full_remote.empty()) << "Test requires cluster with remote ethernet connections";

    // Constrain to chips 0 and 1 (N300 board expansion keeps both).
    std::unordered_set<ChipId> target_chips = {0, 1};
    std::unique_ptr<ClusterDescriptor> constrained_desc =
        ClusterDescriptor::create_constrained_cluster_descriptor(full_desc.get(), target_chips);

    const auto& constrained_remote = constrained_desc->get_ethernet_connections_to_remote_devices();

    // Remote connections for all visible chips must be preserved.
    for (const auto& [chip_id, remote_conns] : full_remote) {
        if (constrained_desc->get_all_chips().count(chip_id) == 0) {
            continue;
        }
        EXPECT_TRUE(constrained_remote.find(chip_id) != constrained_remote.end())
            << "Chip " << chip_id << "'s remote ethernet connections must be present in constrained descriptor";
        EXPECT_EQ(constrained_remote.at(chip_id).size(), remote_conns.size())
            << "All of chip " << chip_id << "'s remote connections must be preserved";
    }
}

TEST(ApiClusterDescriptorOfflineTest, LocalConnectionsConvertedToRemoteWhenFiltering) {
    // Load T3K cluster descriptor (8 chips: 0-7) and filter to chip 0 only.
    // Chip 0 has connections to chips 1, 2, and 4.
    // After filtering (with board expansion), chip 1 will also be visible (same board as 0).
    // Connections from visible chips to non-visible chips (2-7, except 1) should become remote connections.
    // Chip IDs are remapped to 0-based indices, so we match by unique_id to map constrained chips to original.
    std::unique_ptr<ClusterDescriptor> full_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("t3k_cluster_desc.yaml"));
    ASSERT_NE(full_desc, nullptr);

    std::unordered_set<ChipId> target_chips = {0};
    std::unique_ptr<ClusterDescriptor> constrained_desc =
        ClusterDescriptor::create_constrained_cluster_descriptor(full_desc.get(), target_chips);
    ASSERT_NE(constrained_desc, nullptr);

    const auto& constrained_local = constrained_desc->get_ethernet_connections();
    const auto& constrained_remote = constrained_desc->get_ethernet_connections_to_remote_devices();
    const auto& full_chip_unique_ids = full_desc->get_chip_unique_ids();
    const auto& constrained_chip_unique_ids = constrained_desc->get_chip_unique_ids();

    // Build mapping from constrained (remapped) chip ID to original chip ID via unique_id.
    std::unordered_map<ChipId, ChipId> remapped_to_original;
    for (ChipId remapped_id : constrained_desc->get_all_chips()) {
        uint64_t uid = constrained_chip_unique_ids.at(remapped_id);
        for (const auto& [orig_id, orig_uid] : full_chip_unique_ids) {
            if (orig_uid == uid) {
                remapped_to_original[remapped_id] = orig_id;
                break;
            }
        }
        ASSERT_TRUE(remapped_to_original.count(remapped_id) > 0)
            << "Could not find original chip for remapped chip " << remapped_id;
    }

    std::unordered_set<ChipId> original_visible_chips;
    for (const auto& [_, orig] : remapped_to_original) {
        original_visible_chips.insert(orig);
    }

    // Verify connections from visible chips to non-visible chips are converted to remote connections.
    for (ChipId remapped_id : constrained_desc->get_all_chips()) {
        ChipId original_id = remapped_to_original.at(remapped_id);
        const auto& connections = full_desc->get_ethernet_connections().at(original_id);

        for (const auto& [eth_channel, remote_chip_and_channel] : connections) {
            ChipId remote_chip = std::get<0>(remote_chip_and_channel);
            if (original_visible_chips.count(remote_chip) == 0) {
                // Should be converted to remote connection with correct unique_id.
                ASSERT_TRUE(constrained_remote.find(remapped_id) != constrained_remote.end())
                    << "Chip " << remapped_id << " (orig " << original_id << ") should have remote connections";
                ASSERT_TRUE(
                    constrained_remote.at(remapped_id).find(eth_channel) != constrained_remote.at(remapped_id).end())
                    << "Connection from chip " << original_id << " channel " << eth_channel << " to non-visible chip "
                    << remote_chip << " should be in remote connections";
                auto [remote_unique_id, remote_channel] = constrained_remote.at(remapped_id).at(eth_channel);
                EXPECT_EQ(remote_unique_id, full_chip_unique_ids.at(remote_chip))
                    << "Remote unique_id should match chip_unique_ids";
            } else {
                // Should remain as local connection.
                ASSERT_TRUE(constrained_local.find(remapped_id) != constrained_local.end())
                    << "Chip " << remapped_id << " should have local connections";
                EXPECT_TRUE(
                    constrained_local.at(remapped_id).find(eth_channel) != constrained_local.at(remapped_id).end())
                    << "Connection between visible chips should remain local";
            }
        }
    }
}

TEST(ApiMockClusterTest, CreateMockClustersFromAllDescriptors) {
    for (const auto& descriptor_file : test_utils::get_all_cluster_descs()) {
        log_info(LogUMD, "Testing mock cluster creation from: {}", descriptor_file);
        std::unique_ptr<ClusterDescriptor> cluster_desc;
        ASSERT_NO_THROW(cluster_desc = ClusterDescriptor::create_from_yaml(descriptor_file))
            << "Failed to load cluster descriptor from: " << descriptor_file;

        ASSERT_NE(cluster_desc, nullptr) << "Cluster descriptor is null for: " << descriptor_file;
        ASSERT_FALSE(cluster_desc->get_all_chips().empty()) << "Cluster descriptor has no chips: " << descriptor_file;

        // This should return at least mmio chips in their own groups.
        EXPECT_GT(cluster_desc->get_chips_grouped_by_closest_mmio().size(), 0);

        std::unique_ptr<Cluster> mock_cluster_all;
        ASSERT_NO_THROW(
            mock_cluster_all = std::make_unique<Cluster>(
                ClusterOptions{.chip_type = ChipType::MOCK, .cluster_descriptor = cluster_desc.get()}))
            << "Failed to create mock cluster with all chips for: " << descriptor_file;

        ASSERT_NE(mock_cluster_all, nullptr) << "Mock cluster is null for: " << descriptor_file;

        // Writes and reads have no effect but we can check that the mock cluster is created successfully.
        std::vector<uint8_t> data(1024, 0);
        for (auto chip_id : mock_cluster_all->get_target_device_ids()) {
            CoreCoord any_tensix_core = mock_cluster_all->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX)[0];
            mock_cluster_all->write_to_device(data.data(), data.size(), chip_id, any_tensix_core, 0);
            mock_cluster_all->read_from_device(data.data(), chip_id, any_tensix_core, 0, data.size());
        }
    }
}

// Recreates tt-metal's device-init codepath on a mock cluster for every descriptor: construct the
// mock Cluster and run start_device(init_device=true), as MeshDevice::create does.
TEST(ApiMockClusterTest, StartDeviceFromAllDescriptors) {
    for (const auto& descriptor_file : test_utils::get_all_cluster_descs()) {
        log_info(LogUMD, "Starting mock cluster from: {}", descriptor_file);

        std::unique_ptr<ClusterDescriptor> cluster_desc;
        ASSERT_NO_THROW(cluster_desc = ClusterDescriptor::create_from_yaml(descriptor_file))
            << "Failed to load cluster descriptor from: " << descriptor_file;
        ASSERT_NE(cluster_desc, nullptr) << "Cluster descriptor is null for: " << descriptor_file;

        std::unique_ptr<Cluster> mock_cluster;
        ASSERT_NO_THROW(
            mock_cluster = std::make_unique<Cluster>(
                ClusterOptions{.chip_type = ChipType::MOCK, .cluster_descriptor = cluster_desc.get()}))
            << "Failed to create mock cluster for: " << descriptor_file;
        ASSERT_NE(mock_cluster, nullptr) << "Mock cluster is null for: " << descriptor_file;

        // Same init the tt-metal runtime runs (start_driver forces init_device = true).
        EXPECT_NO_THROW(mock_cluster->start_device({.init_device = true}))
            << "start_device failed for mock cluster: " << descriptor_file;
    }
}

TEST(RefreshClusterDescriptionTest, ThrowsForNonSiliconChipType) {
    auto cluster_desc = ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("wormhole_N150.yaml"));
    Cluster cluster(ClusterOptions{.chip_type = ChipType::MOCK, .cluster_descriptor = cluster_desc.get()});
    EXPECT_THROW(cluster.refresh_cluster_description(), std::runtime_error);
}

TEST(ApiClusterDescriptorOfflineTest, PcieLaneCountsLoadedFromYaml) {
    std::unique_ptr<ClusterDescriptor> cluster_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("wormhole_N300_pci_bdf.yaml"));
    const std::unordered_map<ChipId, std::optional<uint32_t>> expected = {{0, 16}};
    EXPECT_EQ(cluster_desc->get_chip_pcie_lane_counts(), expected);
}

TEST(ApiClusterDescriptorOfflineTest, PcieLaneCountsUnknownWhenAbsentFromYaml) {
    std::unique_ptr<ClusterDescriptor> cluster_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("blackhole_P150.yaml"));
    const std::unordered_map<ChipId, std::optional<uint32_t>> expected = {{0, std::nullopt}};
    EXPECT_EQ(cluster_desc->get_chip_pcie_lane_counts(), expected);
}

class ClusterDescriptorRejectedIoDeviceTypeTest : public ::testing::TestWithParam<std::string> {};

TEST_P(ClusterDescriptorRejectedIoDeviceTypeTest, YamlIsRejected) {
    std::ifstream fdesc(test_utils::get_cluster_desc_path("blackhole_P150.yaml"));
    ASSERT_FALSE(fdesc.fail());
    std::stringstream buffer;
    buffer << fdesc.rdbuf();

    EXPECT_THROW(
        ClusterDescriptor::create_from_yaml_content("io_device_type: " + GetParam() + "\n" + buffer.str()),
        error::UmdException<error::RuntimeError>);
}

INSTANTIATE_TEST_SUITE_P(
    UndefinedAndUnknownNames, ClusterDescriptorRejectedIoDeviceTypeTest, ::testing::Values("Undefined", "Bogus"));

TEST(ApiClusterDescriptorOfflineTest, UnrecognizedBoardTypeIsRejected) {
    std::ifstream fdesc(test_utils::get_cluster_desc_path("blackhole_P150.yaml"));
    ASSERT_FALSE(fdesc.fail());
    std::stringstream buffer;
    buffer << fdesc.rdbuf();
    std::string yaml = buffer.str();
    yaml.replace(yaml.find("board_type: p150"), std::string("board_type: p150").size(), "board_type: p15O");

    EXPECT_THROW(ClusterDescriptor::create_from_yaml_content(yaml), error::UmdException<error::RuntimeError>);
}

TEST(ApiClusterDescriptorOfflineTest, CreateFromDescription) {
    ClusterDescription description;
    ChipDescription& chip = description.chips[0];
    chip.arch = tt::ARCH::BLACKHOLE;
    chip.mmio_device_id = 3;
    chip.pci_bdf = "0000:04:00.0";

    std::unique_ptr<ClusterDescriptor> cluster_desc = create_cluster_descriptor(std::move(description));

    EXPECT_EQ(cluster_desc->get_number_of_chips(), 1);
    EXPECT_EQ(cluster_desc->get_arch(0), tt::ARCH::BLACKHOLE);
    EXPECT_EQ(cluster_desc->get_board_type(0), BoardType::CUSTOM_BOARD);
    EXPECT_EQ(cluster_desc->get_chips_with_mmio().at(0), 3);
    EXPECT_EQ(cluster_desc->get_chip_pci_bdfs().at(0), "0000:04:00.0");
    EXPECT_TRUE(cluster_desc->get_ethernet_connections().at(0).empty());
}

TEST(ApiClusterDescriptorOfflineTest, ExtendedBoardIdSurvivesSerializeRoundTrip) {
    ClusterDescription description;
    ChipDescription& chip = description.chips[0];
    chip.arch = tt::ARCH::BLACKHOLE;
    chip.mmio_device_id = 0;
    chip.extended_board_id = "10000781021226451234";

    std::unique_ptr<ClusterDescriptor> reloaded =
        ClusterDescriptor::create_from_yaml_content(create_cluster_descriptor(std::move(description))->serialize());

    EXPECT_EQ(reloaded->get_extended_board_id_for_chip(0), "10000781021226451234");
}

TEST(ApiClusterDescriptorOfflineTest, ExtendedBoardIdFollowsChipWhenConstrained) {
    ClusterDescription description;
    for (ChipId chip_id : {0, 1}) {
        ChipDescription& chip = description.chips[chip_id];
        chip.arch = tt::ARCH::BLACKHOLE;
        chip.mmio_device_id = chip_id;
    }
    description.chips[1].extended_board_id = "10000781021226451234";
    std::unique_ptr<ClusterDescriptor> full_desc = create_cluster_descriptor(std::move(description));

    // Keeping only chip 1 renumbers it to chip 0.
    std::unique_ptr<ClusterDescriptor> constrained_desc =
        ClusterDescriptor::create_constrained_cluster_descriptor(full_desc.get(), {1});

    EXPECT_EQ(constrained_desc->get_extended_board_id_for_chip(0), "10000781021226451234");
}

TEST(ApiClusterDescriptorOfflineTest, MalformedExtendedBoardIdRejected) {
    ClusterDescription description;
    ChipDescription& chip = description.chips[0];
    chip.arch = tt::ARCH::BLACKHOLE;
    chip.mmio_device_id = 0;
    chip.extended_board_id = "10000781021226451ABC";

    EXPECT_THROW(create_cluster_descriptor(std::move(description)), error::UmdException<error::RuntimeError>);
}

TEST(ApiClusterDescriptorOfflineTest, ExtendedBoardIdUnknownWhenAbsentFromYaml) {
    std::unique_ptr<ClusterDescriptor> cluster_desc =
        ClusterDescriptor::create_from_yaml(test_utils::get_cluster_desc_path("blackhole_P150.yaml"));
    EXPECT_EQ(cluster_desc->get_extended_board_id_for_chip(0), std::nullopt);
}

class MockClusterBoardTypeTest : public ::testing::TestWithParam<std::tuple<tt::ARCH, BoardType>> {};

// A simulation client builds its devices from the descriptor its host serializes, so the round trip must
// keep the board type the host uses.
TEST_P(MockClusterBoardTypeTest, SurvivesSerializeRoundTrip) {
    const auto [arch, board_type] = GetParam();
    std::unique_ptr<ClusterDescriptor> reloaded = ClusterDescriptor::create_from_yaml_content(
        ClusterDescriptor::create_mock_cluster({0}, arch, false)->serialize());
    EXPECT_EQ(reloaded->get_board_type(0), board_type);
}

INSTANTIATE_TEST_SUITE_P(
    MockArchs,
    MockClusterBoardTypeTest,
    ::testing::Values(
        std::make_tuple(tt::ARCH::WORMHOLE_B0, BoardType::N150),
        std::make_tuple(tt::ARCH::BLACKHOLE, BoardType::CUSTOM_BOARD),
        std::make_tuple(tt::ARCH::QUASAR, BoardType::CUSTOM_BOARD)));

class ClusterDescriptorPcieLaneCountsTest : public ::testing::TestWithParam<std::string> {};

TEST_P(ClusterDescriptorPcieLaneCountsTest, EntryPerMmioChip) {
    std::unique_ptr<ClusterDescriptor> cluster_desc = ClusterDescriptor::create_from_yaml(GetParam());
    std::set<ChipId> lane_count_chips;
    for (const auto& [chip, _] : cluster_desc->get_chip_pcie_lane_counts()) {
        lane_count_chips.insert(chip);
    }
    std::set<ChipId> mmio_chips;
    for (const auto& [chip, _] : cluster_desc->get_chips_with_mmio()) {
        mmio_chips.insert(chip);
    }
    EXPECT_EQ(lane_count_chips, mmio_chips);
}

TEST_P(ClusterDescriptorPcieLaneCountsTest, SurvivesSerializeRoundTrip) {
    std::unique_ptr<ClusterDescriptor> cluster_desc = ClusterDescriptor::create_from_yaml(GetParam());
    std::unique_ptr<ClusterDescriptor> reloaded =
        ClusterDescriptor::create_from_yaml_content(cluster_desc->serialize());
    EXPECT_EQ(reloaded->get_chip_pcie_lane_counts(), cluster_desc->get_chip_pcie_lane_counts());
}

INSTANTIATE_TEST_SUITE_P(
    AllClusterDescs,
    ClusterDescriptorPcieLaneCountsTest,
    ::testing::ValuesIn(test_utils::get_all_cluster_descs()),
    [](const ::testing::TestParamInfo<std::string>& info) {
        std::string name = std::filesystem::path(info.param).stem().string();
        std::replace_if(
            name.begin(), name.end(), [](char c) { return !std::isalnum(c); }, '_');
        return name;
    });

// Galaxy 2 firmware reports its 20-digit board ID squeezed into the legacy 64-bit layout, with the UPI kept in place.
class BlackholeGalaxy2BoardIdTest : public ::testing::TestWithParam<uint64_t> {};

TEST_P(BlackholeGalaxy2BoardIdTest, MapsToGalaxy2BoardType) {
    EXPECT_EQ(get_board_type_from_board_id(GetParam()), BoardType::UBB_BLACKHOLE_2);
}

INSTANTIATE_TEST_SUITE_P(
    BoardIds,
    BlackholeGalaxy2BoardIdTest,
    ::testing::Values(
        // Template ID flashed on bring-up boards, as seen in the bring-up log.
        0x78000000000,
        // Firmware's own extended board ID test vector (0x0100, 0x0781DC0F26410001) packed into the legacy layout.
        0x01000781F2641001));

// A board UMD does not know yet must still be describable, so its board ID decodes to CUSTOM_BOARD rather than
// throwing.
TEST(BoardIdTest, UnknownUpiMapsToCustomBoardType) {
    // UPI 0x123 is not assigned to any board.
    EXPECT_EQ(get_board_type_from_board_id(0x123000000000), BoardType::CUSTOM_BOARD);
}
