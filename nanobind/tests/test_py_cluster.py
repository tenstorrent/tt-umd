# SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
# SPDX-License-Identifier: Apache-2.0

import unittest
import tt_umd


class TestCluster(unittest.TestCase):
    def test_cluster_functionality(self):
        cluster = tt_umd.Cluster()
        target_device_ids = cluster.get_target_device_ids()
        print("Cluster device IDs:", target_device_ids)
        clocks = cluster.get_clocks()
        print("Cluster clocks:", clocks)

    @unittest.skipUnless(
        hasattr(tt_umd.Cluster, "get_simulation_connection"),
        "Built without simulation support",
    )
    def test_silicon_cluster_has_no_simulation_connection(self):
        if not tt_umd.PCIDevice.enumerate_devices():
            self.skipTest("No PCI devices found")
        cluster = tt_umd.Cluster()

        self.assertIsNone(cluster.get_simulation_connection())
