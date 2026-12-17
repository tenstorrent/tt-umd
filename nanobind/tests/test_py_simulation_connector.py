# SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
# SPDX-License-Identifier: Apache-2.0

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import tt_umd

# The simulation bindings only exist when UMD is built with TT_UMD_BUILD_SIMULATION.
SIMULATION_BUILT = hasattr(tt_umd, "SimulationConnector")

# Setting TT_UMD_SIMULATOR means the simulator tests are expected to run.
# If tt-umd is built without simulation and TT_UMD_SIMULATOR is set, tests will fail.
# Otherwise tests will be skipped
if os.environ.get("TT_UMD_SIMULATOR") and not SIMULATION_BUILT:
    raise ImportError(
        "TT_UMD_SIMULATOR is set, but tt_umd was built without simulation support"
    )

# A host's per-chip sockets are named tt-umd-sim-<chip_id>.sock; a directory holding one is what
# makes UMD classify a path as a live server to attach to.
SOCKET_NAME = "tt-umd-sim-0.sock"


def allocate_in_an_exited_process():
    """Allocate a server directory from a process that has exited since.

    That is what a host that died before tearing anything down leaves behind: a directory whose
    claim nobody holds any more.
    """
    allocate = (
        "import tt_umd; print(tt_umd.SimulationConnector.allocate_server_directory())"
    )
    output = subprocess.run(
        [sys.executable, "-c", allocate],
        env={**os.environ, "PYTHONPATH": os.pathsep.join(sys.path)},
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    return Path(output.splitlines()[-1])


class IsolatedTempDirectoryTestCase(unittest.TestCase):
    """Points TMPDIR at a fresh directory for each test.

    The per-user server namespace lives in the temp dir, so this gives each test its own: a
    concurrent UMD process neither sees its servers nor sweeps them away. Child processes inherit
    it. 0755 like the C++ tests' IsolatedTempDirectory, so another user can still reach a server
    directory inside.
    """

    def setUp(self):
        directory = tempfile.mkdtemp(prefix="tt-umd-test-")
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        os.chmod(directory, 0o755)
        patcher = mock.patch.dict(os.environ, {"TMPDIR": directory})
        patcher.start()
        self.addCleanup(patcher.stop)


@unittest.skipUnless(SIMULATION_BUILT, "UMD was built without simulation support")
class TestSimulationConnector(IsolatedTempDirectoryTestCase):
    def test_role_for_directory_without_sockets_is_host(self):
        with tempfile.TemporaryDirectory() as directory:
            self.assertEqual(
                tt_umd.SimulationConnector.role_for(directory),
                tt_umd.SimulationConnector.Role.HOST,
            )

    def test_allocate_server_directory_claims_distinct_directories(self):
        first = tt_umd.SimulationConnector.allocate_server_directory()
        second = tt_umd.SimulationConnector.allocate_server_directory()
        self.assertTrue(first.is_dir())
        self.assertTrue(second.is_dir())
        self.assertNotEqual(first, second)

    def test_list_servers_reports_an_allocated_directory(self):
        directory = tt_umd.SimulationConnector.allocate_server_directory()
        servers = tt_umd.SimulationConnector.list_servers()
        listed = [server for server in servers if server.directory == directory]
        self.assertEqual(len(listed), 1, f"{directory} missing from {servers}")
        # Nothing serves in it yet, so it has no per-chip sockets.
        self.assertEqual(listed[0].sockets, {})
        self.assertGreaterEqual(listed[0].index, 0)

    def test_listing_leaves_out_and_clears_up_a_server_whose_host_is_gone(self):
        directory = allocate_in_an_exited_process()
        servers = tt_umd.SimulationConnector.list_servers()
        self.assertEqual(
            [server for server in servers if server.directory == directory], []
        )
        # Enumerating is also what clears up, so nothing is left to prune by hand.
        self.assertFalse(directory.exists())

    def test_prune_dead_servers_reports_what_it_cleared(self):
        directory = allocate_in_an_exited_process()
        pruned = [
            server
            for server in tt_umd.SimulationConnector.prune_dead_servers()
            if server.directory == directory
        ]
        self.assertEqual(len(pruned), 1, f"{directory} was not reported as pruned")
        self.assertFalse(directory.exists())
        # Gone means gone: a second sweep has nothing left to report.
        self.assertEqual(
            [
                server
                for server in tt_umd.SimulationConnector.prune_dead_servers()
                if server.directory == directory
            ],
            [],
        )

    def test_scan_servers_reports_both_halves_from_one_pass(self):
        gone = allocate_in_an_exited_process()
        coming_up = tt_umd.SimulationConnector.allocate_server_directory()
        live, removed = tt_umd.SimulationConnector.scan_servers()
        self.assertEqual([s.directory for s in removed if s.directory == gone], [gone])
        self.assertEqual([s.directory for s in live if s.directory == gone], [])
        # The directory this process claimed is on the other side of the same pass.
        self.assertEqual(
            [s.directory for s in live if s.directory == coming_up], [coming_up]
        )
        self.assertFalse(gone.exists())
        self.assertTrue(coming_up.is_dir())

    def test_prune_leaves_a_claimed_directory_with_no_socket_yet_alone(self):
        # This process claimed it and is alive, like a host still coming up.
        directory = tt_umd.SimulationConnector.allocate_server_directory()
        pruned = [
            server
            for server in tt_umd.SimulationConnector.prune_dead_servers()
            if server.directory == directory
        ]
        self.assertEqual(pruned, [])
        self.assertTrue(directory.is_dir())


@unittest.skipUnless(SIMULATION_BUILT, "UMD was built without simulation support")
@unittest.skipUnless(os.environ.get("TT_UMD_SIMULATOR"), "TT_UMD_SIMULATOR is not set")
class TestSimulationConnectorAgainstSimulator(IsolatedTempDirectoryTestCase):
    """Mirrors tests/api/test_simulation_connector.cpp; needs a real simulator build."""

    def test_host_serves_a_socket_a_client_can_attach_to(self):
        server_directory = tt_umd.SimulationConnector.allocate_server_directory()
        try:
            host_options = tt_umd.SimulationConnectorOptions()
            host_options.simulator_directory = Path(os.environ["TT_UMD_SIMULATOR"])
            host_options.serve_over_sockets = True
            host_options.server_directory = server_directory

            self.assertEqual(
                tt_umd.SimulationConnector.role_for(host_options.simulator_directory),
                tt_umd.SimulationConnector.Role.HOST,
            )

            host_connection, host_devices, host_cluster = (
                tt_umd.SimulationConnector.discover(host_options)
            )
            self.assertEqual(len(host_devices), 1)
            self.assertTrue((server_directory / SOCKET_NAME).exists())

            # The host reports what it opened and where it serves.
            self.assertEqual(host_connection.role, tt_umd.SimulationConnector.Role.HOST)
            self.assertEqual(
                host_connection.simulator, Path(os.environ["TT_UMD_SIMULATOR"])
            )
            self.assertEqual(
                host_connection.backend, tt_umd.SimulationBackendType.TTSIM
            )
            self.assertEqual(host_connection.server_directory, server_directory)
            self.assertEqual(
                host_connection.sockets, {0: server_directory / SOCKET_NAME}
            )

            # The server directory now holds a live socket, so pointing at it makes us a client.
            self.assertEqual(
                tt_umd.SimulationConnector.role_for(server_directory),
                tt_umd.SimulationConnector.Role.CLIENT,
            )

            client_options = tt_umd.SimulationConnectorOptions()
            client_options.simulator_directory = server_directory
            client_connection, client_devices, client_cluster = (
                tt_umd.SimulationConnector.discover(client_options)
            )
            self.assertEqual(sorted(client_devices), sorted(host_devices))

            # The point of reporting the topology: a client learns how the cluster looks without a
            # local simulator build, and sees the same chips the host does.
            self.assertIsNotNone(client_cluster)
            self.assertEqual(
                client_cluster.get_all_chips(), host_cluster.get_all_chips()
            )

            # The client builds the device matching the backend the host reports. A TTSim chip is a
            # plain TTDevice; an RTL one an RtlSimulationTTDevice.
            expected_type = (
                tt_umd.TTDevice
                if host_connection.backend == tt_umd.SimulationBackendType.TTSIM
                else tt_umd.RtlSimulationTTDevice
            )
            self.assertIsInstance(host_devices[0], expected_type)
            self.assertIsInstance(client_devices[0], expected_type)

            # The client reports the directory it attached to, and the simulator the host
            # named over the wire.
            self.assertEqual(
                client_connection.role, tt_umd.SimulationConnector.Role.CLIENT
            )
            self.assertEqual(client_connection.server_directory, server_directory)
            self.assertEqual(client_connection.simulator, host_connection.simulator)
            self.assertEqual(client_connection.backend, host_connection.backend)
            self.assertEqual(client_connection.arch, host_connection.arch)

            # What the client writes over the socket, the host sees directly.
            client = client_devices[0]
            soc = client.get_soc_descriptor()
            tensix = soc.get_cores(tt_umd.CoreType.TENSIX)[0]
            core = soc.translate_chip_coord_to_translated(tensix)
            client.noc_write32(core.x, core.y, 0x1000, 0xDEADBEEF)
            self.assertEqual(client.noc_read32(core.x, core.y, 0x1000), 0xDEADBEEF)
            self.assertEqual(
                host_devices[0].noc_read32(core.x, core.y, 0x1000), 0xDEADBEEF
            )
        finally:
            shutil.rmtree(server_directory, ignore_errors=True)

    def test_host_learns_the_server_directory_umd_allocated(self):
        options = tt_umd.SimulationConnectorOptions()
        options.simulator_directory = Path(os.environ["TT_UMD_SIMULATOR"])
        options.serve_over_sockets = True
        # server_directory left empty: UMD allocates one and must report it back.

        connection, _devices, _cluster = tt_umd.SimulationConnector.discover(options)
        try:
            self.assertNotEqual(connection.server_directory, Path(""))
            self.assertTrue(connection.server_directory.is_dir())
            self.assertEqual(connection.sockets[0].parent, connection.server_directory)
        finally:
            shutil.rmtree(connection.server_directory, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
