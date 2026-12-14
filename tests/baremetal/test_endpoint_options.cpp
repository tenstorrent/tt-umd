// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Endpoint options of a Grendel chiplet package device against a transport and a package's bus
// list, and the discovery options that choose the endpoint backend. No device or transport is needed.

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "topology/topology_discovery_options_validation.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt_device/endpoint_options.hpp"

using namespace tt::umd;

// Named, not anonymous: a unity build merges the anonymous namespaces of a batch.
namespace endpoint_options_test {

const std::vector<std::string> PACKAGES = {"mimir_1x1", "mimir_2x", "mmk"};

EndpointDiscoveryOptions endpoint(std::vector<uint32_t> chain_positions = {}) {
    EndpointDiscoveryOptions options;
    options.host = "emu-host";
    options.port = 5555;
    options.chain_positions = std::move(chain_positions);
    return options;
}

// The message of the error validate_endpoint_options raises, or an empty string when it raises none.
std::string validation_error(
    IODeviceType transport, const EndpointDiscoveryOptions& options, const std::string& package) {
    try {
        validate_endpoint_options(transport, options, att::find_package_maps(package));
    } catch (const std::runtime_error& error) {
        return error.what();
    }
    return "";
}

void expect_contains(const std::string& message, const std::string& part) {
    EXPECT_NE(message.find(part), std::string::npos) << "expected '" << part << "' in: " << message;
}

// "<field>: <problem>; expected <x>, got <y>".
void expect_refusal(const std::string& message, const std::string& field, const std::string& got) {
    ASSERT_FALSE(message.empty()) << field;
    expect_contains(message, field + ": ");
    expect_contains(message, "; expected ");
    expect_contains(message, ", got " + got);
}

TEST(EndpointOptions, DefaultsSkipInitAndNameNoChainPositions) {
    const EndpointDiscoveryOptions options;
    EXPECT_TRUE(options.host.empty());
    EXPECT_EQ(options.port, 0);
    EXPECT_EQ(options.jtag2axi_version, Jtag2AxiVersion::V2);
    EXPECT_TRUE(options.skip_init);
    EXPECT_TRUE(options.chain_positions.empty());
}

TEST(EndpointOptions, ChainPositionsResolveToOnePerBusInBusOrder) {
    EXPECT_EQ(
        resolve_chain_positions(IODeviceType::JTAG, endpoint({1, 2, 0}), att::find_package_maps("mmk")),
        (std::vector<uint32_t>{1, 2, 0}));
    EXPECT_EQ(
        resolve_chain_positions(IODeviceType::JTAG, endpoint({1, 2}), att::find_package_maps("mimir_2x")),
        (std::vector<uint32_t>{1, 2}));
    EXPECT_EQ(
        resolve_chain_positions(IODeviceType::JTAG, endpoint({3}), att::find_package_maps("mimir_1x1")),
        (std::vector<uint32_t>{3}));
}

TEST(EndpointOptions, EmptyChainPositionsOnAOneBusPackageResolveToPositionZero) {
    EXPECT_EQ(validation_error(IODeviceType::JTAG, endpoint(), "mimir_1x1"), "");
    EXPECT_EQ(
        resolve_chain_positions(IODeviceType::JTAG, endpoint(), att::find_package_maps("mimir_1x1")),
        (std::vector<uint32_t>{0}));
}

TEST(EndpointOptions, AxiResolvesToNoChainPositions) {
    for (const std::string& package : PACKAGES) {
        EXPECT_EQ(validation_error(IODeviceType::AXI, endpoint(), package), "") << package;
        EXPECT_TRUE(resolve_chain_positions(IODeviceType::AXI, endpoint(), att::find_package_maps(package)).empty())
            << package;
    }
}

TEST(EndpointOptions, JtagAcceptsOneDistinctPositionPerBus) {
    EXPECT_EQ(validation_error(IODeviceType::JTAG, endpoint({1, 2, 0}), "mmk"), "");
    EXPECT_EQ(validation_error(IODeviceType::JTAG, endpoint({1, 2}), "mimir_2x"), "");
    EXPECT_EQ(validation_error(IODeviceType::JTAG, endpoint({0}), "mimir_1x1"), "");
    EXPECT_EQ(validation_error(IODeviceType::JTAG, endpoint({3}), "mimir_1x1"), "");
}

TEST(EndpointOptions, JtagRefusesAChainPositionListOfTheWrongLength) {
    // An empty list stands for {0} on one bus only.
    std::string message = validation_error(IODeviceType::JTAG, endpoint(), "mmk");
    expect_refusal(message, "chain_positions", "{}");
    expect_contains(message, "m0, m1, k0");
    message = validation_error(IODeviceType::JTAG, endpoint(), "mimir_2x");
    expect_refusal(message, "chain_positions", "{}");
    expect_contains(message, "m0, m1");

    message = validation_error(IODeviceType::JTAG, endpoint({1, 2}), "mmk");
    expect_refusal(message, "chain_positions", "2 in {1, 2}");
    expect_contains(message, "expected 3 positions, one per bus (m0, m1, k0)");
    message = validation_error(IODeviceType::JTAG, endpoint({1, 2, 0, 3}), "mmk");
    expect_refusal(message, "chain_positions", "4 in {1, 2, 0, 3}");
    message = validation_error(IODeviceType::JTAG, endpoint({1}), "mimir_2x");
    expect_refusal(message, "chain_positions", "1 in {1}");
    expect_contains(message, "expected 2 positions, one per bus (m0, m1)");
    message = validation_error(IODeviceType::JTAG, endpoint({1, 2, 0}), "mimir_2x");
    expect_refusal(message, "chain_positions", "3 in {1, 2, 0}");
    message = validation_error(IODeviceType::JTAG, endpoint({0, 1}), "mimir_1x1");
    expect_refusal(message, "chain_positions", "2 in {0, 1}");
    expect_contains(message, "expected 1 position, one per bus (m0)");
}

TEST(EndpointOptions, JtagRefusesARepeatedChainPosition) {
    std::string message = validation_error(IODeviceType::JTAG, endpoint({1, 1}), "mimir_2x");
    expect_refusal(message, "chain_positions", "{1, 1}");
    expect_contains(message, "m0, m1");
    message = validation_error(IODeviceType::JTAG, endpoint({1, 1, 0}), "mmk");
    expect_refusal(message, "chain_positions", "{1, 1, 0}");
}

TEST(EndpointOptions, JtagRefusesAnEthernetChipletPositionEqualToADramChipletPosition) {
    std::string message = validation_error(IODeviceType::JTAG, endpoint({1, 2, 1}), "mmk");
    expect_refusal(message, "chain_positions", "{1, 2, 1}");
    expect_contains(message, "m0, m1, k0");
    message = validation_error(IODeviceType::JTAG, endpoint({1, 2, 2}), "mmk");
    expect_refusal(message, "chain_positions", "{1, 2, 2}");
}

TEST(EndpointOptions, EmptyHostIsRefusedOnBothTransports) {
    EndpointDiscoveryOptions options = endpoint();
    options.host.clear();
    expect_refusal(validation_error(IODeviceType::AXI, options, "mmk"), "host", "an empty string");
    options.chain_positions = {1, 2, 0};
    expect_refusal(validation_error(IODeviceType::JTAG, options, "mmk"), "host", "an empty string");
}

TEST(EndpointOptions, ZeroPortIsRefusedOnBothTransports) {
    EndpointDiscoveryOptions options = endpoint();
    options.port = 0;
    expect_refusal(validation_error(IODeviceType::AXI, options, "mmk"), "port", "0");
    options.chain_positions = {1, 2, 0};
    expect_refusal(validation_error(IODeviceType::JTAG, options, "mmk"), "port", "0");
}

TEST(EndpointOptions, AxiRefusesChainPositions) {
    expect_refusal(validation_error(IODeviceType::AXI, endpoint({0}), "mimir_1x1"), "chain_positions", "{0}");
    expect_refusal(validation_error(IODeviceType::AXI, endpoint({1, 2, 0}), "mmk"), "chain_positions", "{1, 2, 0}");
}

TEST(EndpointOptions, JtagRefusesAnUnknownJtag2AxiVersion) {
    EndpointDiscoveryOptions options = endpoint({1, 2, 0});
    options.jtag2axi_version = static_cast<Jtag2AxiVersion>(7);
    const std::string message = validation_error(IODeviceType::JTAG, options, "mmk");
    expect_refusal(message, "jtag2axi_version", "7");
    expect_contains(message, "expected V1 or V2");

    // Read for JTAG only.
    options.chain_positions.clear();
    EXPECT_EQ(validation_error(IODeviceType::AXI, options, "mmk"), "");

    for (const Jtag2AxiVersion version : {Jtag2AxiVersion::V1, Jtag2AxiVersion::V2}) {
        options = endpoint({1, 2, 0});
        options.jtag2axi_version = version;
        EXPECT_EQ(validation_error(IODeviceType::JTAG, options, "mmk"), "");
    }
}

TEST(EndpointOptions, TransportsOtherThanAxiAndJtagAreRefused) {
    expect_refusal(validation_error(IODeviceType::PCIe, endpoint(), "mmk"), "transport", "PCIe");
    expect_refusal(validation_error(IODeviceType::UNDEFINED, endpoint(), "mmk"), "transport", "Undefined");
}

// Discovery options that open a package at a register endpoint over `transport`.
TopologyDiscoveryOptions endpoint_discovery(IODeviceType transport) {
    TopologyDiscoveryOptions options;
    options.io_device_type = transport;
    options.endpoint = endpoint();
    options.soc_descriptor_path = "mmk.yaml";
    return options;
}

// The message of the error validate_discovery_options raises, or an empty string when it raises none.
std::string discovery_validation_error(const TopologyDiscoveryOptions& options) {
    try {
        validate_discovery_options(options);
    } catch (const std::runtime_error& error) {
        return error.what();
    }
    return "";
}

TEST(DiscoveryOptions, EndpointIsUnsetByDefault) {
    const TopologyDiscoveryOptions options;
    EXPECT_FALSE(options.endpoint.has_value());
    EXPECT_EQ(options.io_device_type, IODeviceType::PCIe);
}

TEST(DiscoveryOptions, HostBusSimulatorAndEndpointOptionsAreAccepted) {
    EXPECT_EQ(discovery_validation_error(TopologyDiscoveryOptions{}), "");

    TopologyDiscoveryOptions simulator;
    simulator.simulation = SimulationDiscoveryOptions{};
    EXPECT_EQ(discovery_validation_error(simulator), "");

    EXPECT_EQ(discovery_validation_error(endpoint_discovery(IODeviceType::AXI)), "");
    EXPECT_EQ(discovery_validation_error(endpoint_discovery(IODeviceType::JTAG)), "");
}

TEST(DiscoveryOptions, EndpointWithATransportOtherThanAxiAndJtagIsRefused) {
    expect_refusal(discovery_validation_error(endpoint_discovery(IODeviceType::PCIe)), "io_device_type", "PCIe");
    expect_refusal(
        discovery_validation_error(endpoint_discovery(IODeviceType::UNDEFINED)), "io_device_type", "Undefined");
}

TEST(DiscoveryOptions, AxiAndJtagWithoutAnEndpointAreRefused) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG}) {
        TopologyDiscoveryOptions options;
        options.io_device_type = transport;
        options.soc_descriptor_path = "mmk.yaml";
        const std::string message = discovery_validation_error(options);
        expect_refusal(message, "endpoint", "none");
        expect_contains(message, DeviceTypeToString.at(transport));
    }
}

// The simulation path refuses a transport it does not model with its own error.
TEST(DiscoveryOptions, SimulationWithoutAnEndpointIsNotCheckedForItsTransport) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG}) {
        TopologyDiscoveryOptions options;
        options.io_device_type = transport;
        options.simulation = SimulationDiscoveryOptions{};
        EXPECT_EQ(discovery_validation_error(options), "");
    }
}

TEST(DiscoveryOptions, EndpointTogetherWithSimulationIsRefused) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG}) {
        TopologyDiscoveryOptions options = endpoint_discovery(transport);
        options.simulation = SimulationDiscoveryOptions{};
        const std::string message = discovery_validation_error(options);
        expect_refusal(message, "endpoint", "both");
        expect_contains(message, "simulation");
    }
}

TEST(DiscoveryOptions, EndpointWithTheSafeApiIsRefused) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG}) {
        TopologyDiscoveryOptions options = endpoint_discovery(transport);
        options.use_safe_api = true;
        expect_refusal(discovery_validation_error(options), "use_safe_api", "true");
    }
}

TEST(DiscoveryOptions, EndpointWithoutASocDescriptorPathIsRefused) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG}) {
        TopologyDiscoveryOptions options = endpoint_discovery(transport);
        options.soc_descriptor_path.clear();
        expect_refusal(discovery_validation_error(options), "soc_descriptor_path", "an empty string");
    }
}

// validate_endpoint_options checks them, when the device model is built.
TEST(DiscoveryOptions, TheFieldsOfTheEndpointAreNotCheckedHere) {
    TopologyDiscoveryOptions options = endpoint_discovery(IODeviceType::AXI);
    options.endpoint = EndpointDiscoveryOptions{};
    options.endpoint->chain_positions = {7, 7};
    EXPECT_EQ(discovery_validation_error(options), "");
}

}  // namespace endpoint_options_test
