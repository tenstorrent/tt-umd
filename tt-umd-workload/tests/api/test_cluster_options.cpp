// SPDX-FileCopyrightText: (c) 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "tests/test_utils/bus_transport_mocks.hpp"
#include "tests/test_utils/fetch_local_files.hpp"
#include "topology/topology_discovery_quasar.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device_model/grendel_table_selection.hpp"
#include "tt_device_model/grendel_tt_device_model.hpp"

using namespace tt::umd;
using tt::ChipId;

// Named, not anonymous: a unity build merges the anonymous namespaces of a batch.
namespace cluster_options_test {

// What UMD_THROW and UMD_ASSERT throw for error::RuntimeError.
using UmdRuntimeError = error::UmdException<error::RuntimeError>;

template <typename T, typename = void>
struct HasEndpointField : std::false_type {};

template <typename T>
struct HasEndpointField<T, std::void_t<decltype(std::declval<T>().endpoint)>> : std::true_type {};

// Discovery options that open the package of `descriptor_file` at a register endpoint over `transport`.
TopologyDiscoveryOptions endpoint_discovery(IODeviceType transport, const std::string& descriptor_file) {
    TopologyDiscoveryOptions options;
    options.io_device_type = transport;
    options.soc_descriptor_path = test_utils::get_soc_desc_path(descriptor_file);
    options.endpoint = EndpointDiscoveryOptions{};
    options.endpoint->host = "endpoint-host";
    options.endpoint->port = 5555;
    return options;
}

// A TTDeviceCreator that builds the endpoint model over memory buses and records what it was called with.
struct RecordingCreator {
    TTDeviceCreator creator() {
        return [this](
                   IODeviceType transport,
                   const EndpointDiscoveryOptions& endpoint,
                   const std::shared_ptr<SocArchDescriptor>& descriptor) {
            ++calls;
            this->transport = transport;
            this->endpoint = endpoint;
            this->descriptor = descriptor;
            return std::make_unique<TTDevice>(std::make_unique<GrendelTTDeviceModel>(
                transport,
                endpoint,
                descriptor,
                [this](
                    IODeviceType,
                    const EndpointDiscoveryOptions&,
                    const att::PackageMaps& package,
                    const std::vector<uint32_t>&) {
                    return test_utils::make_memory_buses(package.buses.size(), buses);
                }));
        };
    }

    int calls = 0;
    IODeviceType transport = IODeviceType::UNDEFINED;
    EndpointDiscoveryOptions endpoint;
    std::shared_ptr<SocArchDescriptor> descriptor;
    std::vector<test_utils::MemoryBusTransport*> buses;
};

// The message of the error TopologyDiscovery::discover raises, or an empty string when it raises none.
std::string discover_error(const TopologyDiscoveryOptions& options) {
    try {
        TopologyDiscovery::discover(options);
    } catch (const UmdRuntimeError& error) {
        return error.what();
    }
    return "";
}

void expect_message_contains(const std::string& message, const std::string& part) {
    EXPECT_NE(message.find(part), std::string::npos) << "expected '" << part << "' in: " << message;
}

// A descriptor may list a chip with no links, so emptiness is counted over the chips.
size_t ethernet_link_count(const ClusterDescriptor& cluster_descriptor) {
    size_t links = 0;
    for (const auto& [chip, connections] : cluster_descriptor.get_ethernet_connections()) {
        links += connections.size();
    }
    for (const auto& [chip, connections] : cluster_descriptor.get_ethernet_connections_to_remote_devices()) {
        links += connections.size();
    }
    return links;
}

// Verifies the documented defaults of a freshly constructed ClusterOptions{}.
TEST(ClusterOptions, Defaults) {
    ClusterOptions opts{};

    // Host memory channels default to nullopt so the auto-calculate path runs in construct_cluster.
    EXPECT_EQ(opts.num_host_mem_ch_per_mmio_device, std::nullopt);
    EXPECT_EQ(opts.chip_type, ChipType::SILICON);
    EXPECT_TRUE(opts.target_devices.empty());
    EXPECT_FALSE(opts.topology_discovery_options.endpoint.has_value());

    // An explicit 0 is distinct from nullopt and must be preserved.
    ClusterOptions explicit_zero{.num_host_mem_ch_per_mmio_device = 0};
    ASSERT_TRUE(explicit_zero.num_host_mem_ch_per_mmio_device.has_value());
    EXPECT_EQ(explicit_zero.num_host_mem_ch_per_mmio_device.value(), 0u);
}

// The endpoint settings are one optional struct of the discovery options; ClusterOptions carries none.
TEST(ClusterOptions, EndpointSettingsLiveInTheDiscoveryOptions) {
    EXPECT_FALSE(HasEndpointField<ClusterOptions>::value);
    EXPECT_TRUE(HasEndpointField<TopologyDiscoveryOptions>::value);

    const EndpointDiscoveryOptions endpoint;
    EXPECT_TRUE(endpoint.skip_init);
    EXPECT_TRUE(endpoint.chain_positions.empty());
}

// Cluster(ClusterOptions) must be explicit to prevent implicit conversions at call sites.
TEST(ClusterTest, ConstructorIsExplicit) {
    // Explicit construction from ClusterOptions must be allowed.
    EXPECT_TRUE((std::is_constructible_v<Cluster, ClusterOptions>))
        << "Cluster should be explicitly constructible from ClusterOptions.";

    // Implicit conversion from ClusterOptions must be blocked.
    EXPECT_FALSE((std::is_convertible_v<ClusterOptions, Cluster>))
        << "API Violation: Cluster(ClusterOptions) must be explicit to prevent implicit conversion!";
}

TEST(QuasarDiscovery, EndpointDiscoveryBuildsOneChipFromTheDescriptor) {
    struct Case {
        IODeviceType transport;
        std::vector<uint32_t> chain_positions;
    };

    for (const Case& test_case : {Case{IODeviceType::AXI, {}}, Case{IODeviceType::JTAG, {1, 2, 0}}}) {
        const std::string transport_name = DeviceTypeToString.at(test_case.transport);
        TopologyDiscoveryOptions options = endpoint_discovery(test_case.transport, "mmk.yaml");
        options.endpoint->chain_positions = test_case.chain_positions;
        const auto descriptor = std::make_shared<SocArchDescriptor>(options.soc_descriptor_path);
        RecordingCreator recorder;

        TopologyDiscoveryQuasar discovery(descriptor, options, recorder.creator());
        auto [cluster_descriptor, devices] = discovery.discover();

        // The creator is reached once, through create_endpoint_device, with the transport, the
        // endpoint and the descriptor.
        EXPECT_EQ(recorder.calls, 1) << transport_name;
        EXPECT_EQ(recorder.transport, test_case.transport) << transport_name;
        EXPECT_EQ(recorder.endpoint.host, "endpoint-host") << transport_name;
        EXPECT_EQ(recorder.endpoint.port, 5555) << transport_name;
        EXPECT_EQ(recorder.endpoint.chain_positions, test_case.chain_positions) << transport_name;
        EXPECT_EQ(recorder.descriptor, descriptor) << transport_name;

        ASSERT_NE(cluster_descriptor, nullptr) << transport_name;
        EXPECT_EQ(cluster_descriptor->get_all_chips(), std::unordered_set<ChipId>{0}) << transport_name;
        EXPECT_TRUE(cluster_descriptor->is_chip_mmio_capable(0)) << transport_name;
        EXPECT_EQ(cluster_descriptor->get_chips_with_mmio().at(0), 0) << transport_name;
        EXPECT_EQ(cluster_descriptor->get_arch(0), tt::ARCH::QUASAR) << transport_name;
        EXPECT_EQ(cluster_descriptor->get_io_device_type(), test_case.transport) << transport_name;
        EXPECT_EQ(ethernet_link_count(*cluster_descriptor), 0u) << transport_name;
        EXPECT_TRUE(cluster_descriptor->get_active_eth_channels(0).empty()) << transport_name;

        ASSERT_EQ(devices.size(), 1u) << transport_name;
        ASSERT_NE(devices.count(0), 0u) << transport_name;
        ASSERT_NE(devices.at(0), nullptr) << transport_name;
        EXPECT_EQ(devices.at(0)->get_arch(), tt::ARCH::QUASAR) << transport_name;
        // Initialized by discovery: the device has the package's cores.
        EXPECT_EQ(devices.at(0)->get_soc_descriptor().get_cores(tt::CoreType::ETH).size(), 8u) << transport_name;
        EXPECT_EQ(devices.at(0)->get_soc_descriptor().get_cores(tt::CoreType::SMC).size(), 2u) << transport_name;

        // Discovery reads nothing from the package: its eth cores are CCEs with no ethernet firmware.
        ASSERT_EQ(recorder.buses.size(), 3u) << transport_name;
        for (const test_utils::MemoryBusTransport* bus : recorder.buses) {
            EXPECT_TRUE(bus->transfers.empty()) << transport_name;
        }
    }
}

TEST(QuasarDiscovery, EndpointDiscoveryOfADramChipletOnlyPackageBuildsOneChip) {
    const TopologyDiscoveryOptions options = endpoint_discovery(IODeviceType::AXI, "mimir_1x1.yaml");
    RecordingCreator recorder;
    TopologyDiscoveryQuasar discovery(
        std::make_shared<SocArchDescriptor>(options.soc_descriptor_path), options, recorder.creator());
    auto [cluster_descriptor, devices] = discovery.discover();

    EXPECT_EQ(recorder.calls, 1);
    EXPECT_EQ(cluster_descriptor->get_all_chips(), std::unordered_set<ChipId>{0});
    EXPECT_TRUE(cluster_descriptor->is_chip_mmio_capable(0));
    EXPECT_EQ(ethernet_link_count(*cluster_descriptor), 0u);
    EXPECT_EQ(devices.size(), 1u);
}

// create_topology_discovery validates the discovery options before anything else.
TEST(QuasarDiscovery, DiscoverValidatesItsOptionsFirst) {
    TopologyDiscoveryOptions wrong_transport = endpoint_discovery(IODeviceType::PCIe, "mmk.yaml");
    expect_message_contains(discover_error(wrong_transport), "io_device_type: ");

    TopologyDiscoveryOptions no_endpoint;
    no_endpoint.io_device_type = IODeviceType::AXI;
    expect_message_contains(discover_error(no_endpoint), "endpoint: ");

    // Before the descriptor is read: this path names no file.
    TopologyDiscoveryOptions safe_api = endpoint_discovery(IODeviceType::AXI, "mmk.yaml");
    safe_api.soc_descriptor_path = "/nonexistent/descriptor.yaml";
    safe_api.use_safe_api = true;
    expect_message_contains(discover_error(safe_api), "use_safe_api: ");
}

TEST(QuasarDiscovery, DiscoverRefusesAnEndpointWithADescriptorOfAnotherArchitecture) {
    const std::string message = discover_error(endpoint_discovery(IODeviceType::AXI, "wormhole_b0_8x10.yaml"));
    expect_message_contains(message, "QUASAR");
    expect_message_contains(message, "wormhole_b0_8x10.yaml");
}

// The static would run discovery again, which opens a second connection to the endpoint.
TEST(QuasarDiscovery, CreateClusterDescriptorRefusesAnEndpoint) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG}) {
        const TopologyDiscoveryOptions options = endpoint_discovery(transport, "mmk.yaml");
        try {
            Cluster::create_cluster_descriptor(options.soc_descriptor_path, transport, options);
            ADD_FAILURE() << "create_cluster_descriptor() did not throw.";
        } catch (const UmdRuntimeError& error) {
            expect_message_contains(error.what(), "create_cluster_descriptor()");
            expect_message_contains(error.what(), "get_cluster_description()");
        }
    }
}

// The refusal comes before the bus is probed, so it holds whatever devices are installed.
TEST(QuasarDiscovery, ChipletPackageOverTheKernelDriverIsRefusedAsTheDeviceModelRefusesIt) {
    for (const std::string file : {"mimir_1x1.yaml", "mimir_2x_package.yaml", "mmk.yaml"}) {
        TopologyDiscoveryOptions options;
        options.io_device_type = IODeviceType::PCIe;
        options.soc_descriptor_path = test_utils::get_soc_desc_path(file);
        const SocArchDescriptor descriptor(options.soc_descriptor_path);
        ASSERT_TRUE(descriptor.get_package_name().has_value()) << file;
        const std::string refusal = chiplet_package_over_kernel_driver_refusal(*descriptor.get_package_name());
        expect_message_contains(refusal, "not supported yet");
        expect_message_contains(refusal, "endpoint");

        // The direct path: the table selection every Grendel device model constructor starts with.
        std::string model_message;
        try {
            select_address_table(descriptor, IODeviceType::PCIe);
        } catch (const UmdRuntimeError& error) {
            model_message = error.what();
        }
        expect_message_contains(model_message, refusal);

        expect_message_contains(discover_error(options), refusal);

        ClusterOptions cluster_options;
        cluster_options.topology_discovery_options = options;
        try {
            Cluster cluster(cluster_options);
            ADD_FAILURE() << file << ": the Cluster opened.";
        } catch (const UmdRuntimeError& error) {
            expect_message_contains(error.what(), refusal);
        }
    }
}

// Without `package` nothing is refused before the bus is probed: with no device installed discovery
// finds nothing, and with one installed the architecture checks that follow the probe decide.
TEST(QuasarDiscovery, NoPackageOverTheKernelDriverIsLeftToTheBusProbe) {
    TopologyDiscoveryOptions plain_quasar;
    plain_quasar.io_device_type = IODeviceType::PCIe;
    plain_quasar.soc_descriptor_path = test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml");
    ASSERT_FALSE(SocArchDescriptor(plain_quasar.soc_descriptor_path).get_package_name().has_value());
    TopologyDiscoveryOptions no_descriptor;
    no_descriptor.io_device_type = IODeviceType::PCIe;

    const bool no_device = PCIDevice::enumerate_devices().empty();
    for (const TopologyDiscoveryOptions& options : {plain_quasar, no_descriptor}) {
        const std::string message = discover_error(options);
        EXPECT_EQ(message.find("not supported yet"), std::string::npos) << message;
        if (no_device) {
            EXPECT_EQ(message, "") << options.soc_descriptor_path;
        }
    }
}

#ifndef TT_UMD_BUILD_GRENDEL_JTAG
// Discovery creates its device through create_tt_device, which needs the chippy-backed transports.
TEST(QuasarDiscovery, DiscoverAndClusterWithoutTheBuildOptionNameTheOption) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG}) {
        const TopologyDiscoveryOptions options = endpoint_discovery(transport, "mimir_1x1.yaml");
        expect_message_contains(discover_error(options), "TT_UMD_BUILD_GRENDEL_JTAG");

        ClusterOptions cluster_options;
        cluster_options.topology_discovery_options = options;
        try {
            Cluster cluster(cluster_options);
            ADD_FAILURE() << "The Cluster opened.";
        } catch (const UmdRuntimeError& error) {
            expect_message_contains(error.what(), "TT_UMD_BUILD_GRENDEL_JTAG");
        }
    }
}
#endif

}  // namespace cluster_options_test
