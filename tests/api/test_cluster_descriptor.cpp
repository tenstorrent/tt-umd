// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tests/test_utils/device_test_utils.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"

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

TEST(TestClusterDescriptor, DetectArch) {
    std::unique_ptr<ClusterDescriptor> cluster_desc = Cluster::create_cluster_descriptor();

    if (cluster_desc->get_number_of_chips() == 0) {
        // Expect it to be invalid if no devices are found.
        EXPECT_THROW(cluster_desc->get_arch(0), std::runtime_error);
    } else {
        tt::ARCH arch = cluster_desc->get_arch(0);
        EXPECT_NE(arch, tt::ARCH::Invalid);

        // Test that cluster descriptor and PCIDevice::enumerate_devices_info() return the same set of chips.
        std::map<int, PciDeviceInfo> pci_device_infos = PCIDevice::enumerate_devices_info();
        std::unordered_set<ChipId> pci_chips_set;
        for (const auto& [pci_device_number, _] : pci_device_infos) {
            pci_chips_set.insert(pci_device_number);
        }

        std::unordered_map<ChipId, ChipId> chips_with_mmio = cluster_desc->get_chips_with_mmio();
        std::unordered_set<ChipId> cluster_chips_set;
        for (const auto& [_, pci_device_number] : chips_with_mmio) {
            cluster_chips_set.insert(pci_device_number);
        }

        EXPECT_EQ(pci_chips_set, cluster_chips_set);

        // Test that cluster descriptor holds the same arch as pci_device.
        for (auto [chip, pci_device_number] : cluster_desc->get_chips_with_mmio()) {
            EXPECT_EQ(cluster_desc->get_arch(chip), pci_device_infos.at(pci_device_number).get_arch());
        }
    }
}

TEST(TestClusterDescriptor, PcieLaneCounts) {
    std::unique_ptr<Cluster> cluster = std::make_unique<Cluster>();
    const ClusterDescriptor* cluster_desc = cluster->get_cluster_description();
    if (cluster_desc->get_io_device_type() != IODeviceType::PCIe) {
        GTEST_SKIP() << "PCIe lane counts are only recorded for PCIe-attached chips.";
    }

    const auto& lane_counts = cluster_desc->get_chip_pcie_lane_counts();
    const std::map<int, PciDeviceInfo> pci_devices_info = PCIDevice::enumerate_devices_info();
    for (const auto& [chip, device_id] : cluster_desc->get_chips_with_mmio()) {
        ASSERT_TRUE(lane_counts.count(chip)) << "No PCIe lane count entry for chip " << chip;
        EXPECT_EQ(lane_counts.at(chip), pci_devices_info.at(device_id).get_current_link_width());
    }
}

TEST(TestClusterDescriptor, BasicFunctionality) {
    std::unique_ptr<ClusterDescriptor> cluster_desc = Cluster::create_cluster_descriptor();

    std::unordered_set<ChipId> all_chips = cluster_desc->get_all_chips();
    std::unordered_map<ChipId, EthCoord> eth_chip_coords = cluster_desc->get_chip_locations();
    std::unordered_map<ChipId, ChipId> local_chips_to_pci_device_id = cluster_desc->get_chips_with_mmio();
    std::unordered_set<ChipId> local_chips;
    std::unordered_set<ChipId> remote_chips;

    for (auto chip_id : all_chips) {
        if (cluster_desc->is_chip_mmio_capable(chip_id)) {
            local_chips.insert(chip_id);
        }
        if (cluster_desc->is_chip_remote(chip_id)) {
            remote_chips.insert(chip_id);
        }
    }

    bool is_baremetal = all_chips.empty();
    bool is_6u = all_chips.size() == 32;
    if (!is_baremetal && !is_6u && cluster_desc->get_arch() == tt::ARCH::WORMHOLE_B0) {
        EXPECT_EQ(eth_chip_coords.size(), all_chips.size());
    }

    std::unordered_map<ChipId, std::unordered_set<ChipId>> chips_grouped_by_closest_mmio =
        cluster_desc->get_chips_grouped_by_closest_mmio();
}

TEST(TestClusterDescriptor, EthernetConnectivity) {
    std::unique_ptr<ClusterDescriptor> cluster_desc = Cluster::create_cluster_descriptor();

    auto ethernet_connections = cluster_desc->get_ethernet_connections();
    for (const auto& [chip, connections] : ethernet_connections) {
        for (const auto& [channel, remote_chip_and_channel] : connections) {
            std::cout << "Ethernet connection from chip " << chip << " channel " << channel << " to chip "
                      << std::get<0>(remote_chip_and_channel) << " channel " << std::get<1>(remote_chip_and_channel)
                      << std::endl;
        }
    }

    auto chips_with_mmio = cluster_desc->get_chips_with_mmio();
    for (const auto& [chip, mmio_chip] : chips_with_mmio) {
        std::cout << "Chip " << chip << " has MMIO on PCI id " << mmio_chip << std::endl;
    }

    for (auto chip : cluster_desc->get_all_chips()) {
        // Wormhole has 16 and Blackhole has 14 ethernet channels.
        for (int eth_chan = 0;
             eth_chan < create_architecture_implementation(cluster_desc->get_arch(chip))->get_num_eth_channels();
             eth_chan++) {
            bool has_active_link = cluster_desc->ethernet_core_has_active_ethernet_link(chip, eth_chan);
            std::cout << "Chip " << chip << " channel " << eth_chan << " has active link: " << has_active_link
                      << std::endl;

            if (!has_active_link) {
                continue;
            }
            std::tuple<ChipId, EthernetChannel> remote_chip_and_channel =
                cluster_desc->get_chip_and_channel_of_remote_ethernet_core(chip, eth_chan);
            std::cout << "Chip " << chip << " channel " << eth_chan << " has remote chip "
                      << std::get<0>(remote_chip_and_channel) << " channel " << std::get<1>(remote_chip_and_channel)
                      << std::endl;
        }
    }

    for (auto chip : cluster_desc->get_all_chips()) {
        std::cout << "Chip " << chip << " has the following active ethernet channels: ";
        for (auto eth_chan : cluster_desc->get_active_eth_channels(chip)) {
            std::cout << eth_chan << " ";
        }
        std::cout << std::endl;
        std::cout << " and following idle ethernet channels: ";
        for (auto eth_chan : cluster_desc->get_idle_eth_channels(chip)) {
            std::cout << eth_chan << " ";
        }
        std::cout << std::endl;
    }
}

TEST(TestClusterDescriptor, PrintClusterDescriptor) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    // In case of u6 galaxy and blackhole, we generate the cluster descriptor.
    // For wormhole we still use create-ethernet-map.
    std::filesystem::path cluster_path;
    cluster_path = Cluster::create_cluster_descriptor()->serialize_to_file();

    std::cout << "Cluster descriptor file path: " << cluster_path << std::endl;
    std::cout << "Contents:" << std::endl;
    std::ifstream file(cluster_path);  // open the file
    std::string line;
    while (std::getline(file, line)) {
        std::cout << line << std::endl;
    }
    file.close();
}

TEST(TestClusterDescriptor, VerifyEthConnections) {
    std::unique_ptr<ClusterDescriptor> cluster_desc = Cluster::create_cluster_descriptor();

    std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>>
        eth_connections = cluster_desc->get_ethernet_connections();
    // Check that all ethernet connections are bidirectional.
    for (const auto& [chip, connections] : cluster_desc->get_ethernet_connections()) {
        for (const auto& [channel, remote_chip_and_channel] : connections) {
            auto [remote_chip, remote_channel] = remote_chip_and_channel;

            ASSERT_TRUE(eth_connections.find(remote_chip) != eth_connections.end())
                << "Remote chip " << remote_chip << " not found in ethernet connections.";
            ASSERT_TRUE(eth_connections.at(remote_chip).find(remote_channel) != eth_connections.at(remote_chip).end())
                << "Remote channel " << remote_channel << " not found in ethernet connections for remote chip "
                << remote_chip;
        }
    }
}

/**
 * This test is used to verify that we are running on some well known topologies.
 * Since UMD can be run in custom topologies, this is mostly used for CI, to try and verify
 * that we don't have problems on standard topologies. However, bugs could lead to T3K being recognizible as
 * single N300 or something similar, but this should raise our confidence of standard topologies working as
 * expected.
 */
TEST(TestClusterDescriptor, VerifyStandardTopology) {
    std::unique_ptr<ClusterDescriptor> cluster_desc = Cluster::create_cluster_descriptor();

    auto all_chips = cluster_desc->get_all_chips();

    switch (all_chips.size()) {
        // This covers N150, P100, P150.
        case 1: {
            auto chips_with_mmio = cluster_desc->get_chips_with_mmio();
            EXPECT_EQ(chips_with_mmio.size(), 1);

            auto eth_connections = cluster_desc->get_ethernet_connections();
            EXPECT_EQ(count_connections(eth_connections), 0);

            for (auto chip : all_chips) {
                BoardType board_type = cluster_desc->get_board_type(chip);
                EXPECT_TRUE(
                    board_type == BoardType::N150 || board_type == BoardType::P100 || board_type == BoardType::P150)
                    << "Unexpected board type for chip " << chip << ": " << static_cast<int>(board_type);
            }
            break;
        }

        // This covers N300, P300.
        case 2: {
            auto chips_with_mmio = cluster_desc->get_chips_with_mmio();

            const BoardType board_type = cluster_desc->get_board_type(*all_chips.begin());
            if (board_type == BoardType::N300) {
                EXPECT_EQ(chips_with_mmio.size(), 1);
            } else if (board_type == BoardType::P300) {
                EXPECT_TRUE(chips_with_mmio.size() == 1 || chips_with_mmio.size() == 2)
                    << "Unexpected number of mmio capable chips for P300: " << chips_with_mmio.size();
            }

            auto eth_connections = cluster_desc->get_ethernet_connections();
            EXPECT_EQ(count_connections(eth_connections), 4);

            for (auto chip : all_chips) {
                BoardType board_type = cluster_desc->get_board_type(chip);
                EXPECT_TRUE(board_type == BoardType::N300 || board_type == BoardType::P300)
                    << "Unexpected board type for chip " << chip << ": " << static_cast<int>(board_type);
            }
            break;
        }

        // This covers Quietbox 2/Quietbox GE (2 P300 cards = 4 chips).
        case 4: {
            switch (cluster_desc->get_arch()) {
                case tt::ARCH::BLACKHOLE: {
                    auto chips_with_mmio = cluster_desc->get_chips_with_mmio();
                    EXPECT_EQ(chips_with_mmio.size(), 4);

                    auto eth_connections = cluster_desc->get_ethernet_connections();
                    EXPECT_EQ(count_connections(eth_connections), 16);

                    for (auto chip : all_chips) {
                        BoardType board_type = cluster_desc->get_board_type(chip);
                        EXPECT_TRUE(board_type == BoardType::P300)
                            << "Unexpected board type for chip " << chip << ": " << static_cast<int>(board_type);
                    }
                    break;
                }
                default: {
                    throw std::runtime_error("Unexpected architecture for 4-chip cluster descriptor.");
                }
            }
            break;
        }

        // This covers Wormhole T3K (Loudbox and Quietbox), as well as Blackhole loudbox.
        case 8: {
            switch (cluster_desc->get_arch()) {
                case tt::ARCH::WORMHOLE_B0: {
                    auto chips_with_mmio = cluster_desc->get_chips_with_mmio();
                    EXPECT_EQ(chips_with_mmio.size(), 4);

                    auto eth_connections = cluster_desc->get_ethernet_connections();
                    EXPECT_EQ(count_connections(eth_connections), 40);

                    for (auto chip : all_chips) {
                        BoardType board_type = cluster_desc->get_board_type(chip);
                        EXPECT_TRUE(board_type == BoardType::N300)
                            << "Unexpected board type for chip " << chip << ": " << static_cast<int>(board_type);
                    }
                    break;
                }
                case tt::ARCH::BLACKHOLE: {
                    auto chips_with_mmio = cluster_desc->get_chips_with_mmio();
                    EXPECT_EQ(chips_with_mmio.size(), 8);

                    auto eth_connections = cluster_desc->get_ethernet_connections();
                    EXPECT_EQ(count_connections(eth_connections), 40);

                    for (auto chip : all_chips) {
                        BoardType board_type = cluster_desc->get_board_type(chip);
                        EXPECT_TRUE(board_type == BoardType::P150)
                            << "Unexpected board type for chip " << chip << ": " << static_cast<int>(board_type);
                    }
                    break;
                }
                default: {
                    throw std::runtime_error("Unexpected architecture for 8-chip cluster descriptor.");
                }
            }
            break;
        }

        // This covers 6U galaxy.
        case 32: {
            GTEST_SKIP() << "Skipping test for 6U Wormhole galaxy since ETH links are flaky and the test fails from "
                            "time to time.";

            auto chips_with_mmio = cluster_desc->get_chips_with_mmio();
            EXPECT_EQ(chips_with_mmio.size(), 32);

            auto eth_connections = cluster_desc->get_ethernet_connections();
            EXPECT_EQ(count_connections(eth_connections), 512);

            for (auto chip : all_chips) {
                BoardType board_type = cluster_desc->get_board_type(chip);
                EXPECT_TRUE(board_type == BoardType::UBB)
                    << "Unexpected board type for chip " << chip << ": " << static_cast<int>(board_type);
            }
            break;
        }

        default: {
            throw std::runtime_error(
                "Unexpected number of chips in the cluster descriptor: " + std::to_string(all_chips.size()));
        }
    }
}

// It is expected that logical ETH channel numbers are in the range [0, num_channels) for each
// chip. This is needed because of eth id readouts for Blackhole that don't take harvesting
// into acount. This test verifies that both for Wormhole and Blackhole.
TEST(TestClusterDescriptor, TestClusterLogicalETHChannelsConnectivity) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    ClusterDescriptor* cluster_desc = cluster->get_cluster_description();

    for (const auto& [chip, connections] : cluster_desc->get_ethernet_connections()) {
        const size_t num_channels_local_chip = cluster->get_soc_descriptor(chip).get_cores(CoreType::ETH).size();
        for (const auto& [channel, remote_chip_and_channel] : connections) {
            auto [remote_chip, remote_channel] = remote_chip_and_channel;

            const size_t num_channels_remote_chip =
                cluster->get_soc_descriptor(remote_chip).get_cores(CoreType::ETH).size();

            EXPECT_TRUE(channel < num_channels_local_chip);
            EXPECT_TRUE(remote_channel < num_channels_remote_chip);
        }
    }
}

// Test that TopologyDiscovery works in both default (high-power) and low-power modes.
// Both modes should discover the same set of devices and produce equivalent cluster descriptors.
TEST(TestClusterDescriptor, TopologyDiscoveryPowerModes) {
    // Default mode (high power).
    TopologyDiscoveryOptions default_options;
    default_options.discover_remote_devices = false;
    auto [desc_default, devices_default] = TopologyDiscovery::discover(default_options);

    // Low-power mode.
    TopologyDiscoveryOptions low_power_options;
    low_power_options.discover_remote_devices = false;
    low_power_options.low_power = true;
    auto [desc_low_power, devices_low_power] = TopologyDiscovery::discover(low_power_options);

    // Both modes should discover the same number of chips.
    EXPECT_EQ(desc_default->get_number_of_chips(), desc_low_power->get_number_of_chips());

    // Both modes should discover the same set of chips.
    EXPECT_EQ(desc_default->get_all_chips(), desc_low_power->get_all_chips());

    // Both modes should discover the same MMIO-capable chips.
    EXPECT_EQ(desc_default->get_chips_with_mmio(), desc_low_power->get_chips_with_mmio());

    // Both modes should report the same architecture for each chip.
    for (auto chip_id : desc_default->get_all_chips()) {
        EXPECT_EQ(desc_default->get_arch(chip_id), desc_low_power->get_arch(chip_id));
    }
}

// Quasar has no firmware or ethernet to discover from yet, so each local Quasar device is found as
// an unconnected chip. Discovery reads nothing from the device, so this is safe on the emulator.
TEST(TestClusterDescriptor, TopologyDiscoveryFindsQuasarDevicesAsUnconnectedChips) {
    const std::vector<int> device_ids = PCIDevice::enumerate_devices();
    if (device_ids.empty() || PCIDevice(device_ids.front()).get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "No Quasar device is bound to the driver.";
    }

    auto [cluster_desc, devices] = TopologyDiscovery::discover(TopologyDiscoveryOptions{});

    ASSERT_FALSE(devices.empty());
    EXPECT_EQ(cluster_desc->get_arch(), tt::ARCH::QUASAR);
    EXPECT_EQ(cluster_desc->get_chips_with_mmio().size(), devices.size());
    for (auto chip_id : cluster_desc->get_all_chips()) {
        EXPECT_TRUE(cluster_desc->get_ethernet_connections().at(chip_id).empty());
    }
    EXPECT_TRUE(cluster_desc->get_ethernet_connections_to_remote_devices().empty());
    // A device number tells devices apart within this run only, so it is not a chip identity.
    EXPECT_FALSE(cluster_desc->has_authentic_chip_unique_ids());
}
