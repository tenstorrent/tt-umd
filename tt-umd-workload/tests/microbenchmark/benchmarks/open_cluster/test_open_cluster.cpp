// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <nanobench.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/microbenchmark_utils.hpp"
#include "test_utils/fetch_local_files.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"

namespace tt {
enum class ARCH;
}  // namespace tt

using namespace tt::umd;
using namespace tt::umd::test::utils;

// Measure the time it takes to open/construct a Cluster object with default ClusterOptions.
TEST(MicrobenchmarkOpenCluster, ClusterConstructor) {
    const std::vector<int> device_numbers = enumerate_tt_devices();
    ASSERT_FALSE(device_numbers.empty());
    const tt::ARCH arch = get_tt_device_arch(device_numbers.front());

    ClusterOptions options;
    options.num_host_mem_ch_per_mmio_device = 0;

    auto bench = ankerl::nanobench::Bench()
                     .maxEpochTime(std::chrono::seconds(30))
                     .epochs(100)
                     .title("ClusterConstructor")
                     .unit("cluster")
                     .minEpochIterations(10);
    bench.name("default").run([&] {
        std::unique_ptr<Cluster> cluster = std::make_unique<Cluster>(options);
        ankerl::nanobench::doNotOptimizeAway(cluster);
    });

    options.topology_discovery_options.soc_descriptor_path = test_utils::get_soc_descriptor_path(arch);
    bench.name("from sdesc").run([&] {
        std::unique_ptr<Cluster> cluster = std::make_unique<Cluster>(options);
        ankerl::nanobench::doNotOptimizeAway(cluster);
    });
    test::utils::export_results(bench);
}

TEST(MicrobenchmarkOpenCluster, TopologyDiscovery) {
    auto bench =
        ankerl::nanobench::Bench().maxEpochTime(std::chrono::seconds(30)).title("TopologyDiscovery").unit("discovery");
    bench.name("default").run([&] {
        auto [cluster_descriptor, devices] = TopologyDiscovery::discover({});
        ankerl::nanobench::doNotOptimizeAway(devices);
    });
    bench.name("local only").run([&] {
        auto [cluster_descriptor, devices] = TopologyDiscovery::discover({.discover_remote_devices = false});
        ankerl::nanobench::doNotOptimizeAway(devices);
    });

    const std::vector<int> device_numbers = enumerate_tt_devices();
    ASSERT_FALSE(device_numbers.empty());
    const tt::ARCH arch = get_tt_device_arch(device_numbers.front());
    std::string sdesc_path = test_utils::get_soc_descriptor_path(arch);

    bench.name("default with sdesc_path").run([&] {
        auto [cluster_descriptor, devices] = TopologyDiscovery::discover({.soc_descriptor_path = sdesc_path});
        ankerl::nanobench::doNotOptimizeAway(devices);
    });
    bench.name("local only with sdesc_path").run([&] {
        auto [cluster_descriptor, devices] =
            TopologyDiscovery::discover({.discover_remote_devices = false, .soc_descriptor_path = sdesc_path});
        ankerl::nanobench::doNotOptimizeAway(devices);
    });

    test::utils::export_results(bench);
}
