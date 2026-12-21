# SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
# SPDX-License-Identifier: Apache-2.0

import concurrent.futures
import glob
import multiprocessing
import os
import unittest

import tt_umd

# The simulation bindings only exist when UMD is built with TT_UMD_BUILD_SIMULATION.
SIMULATION_BUILT = hasattr(tt_umd, "create_simulation_tt_device")

if os.environ.get("TT_UMD_SIMULATOR") and not SIMULATION_BUILT:
    raise ImportError(
        "TT_UMD_SIMULATOR is set, but tt_umd was built without simulation support"
    )


N300_DESCRIPTOR = os.path.join(
    os.path.dirname(os.path.abspath(__file__)),
    "../../descriptors/cluster_descriptor_examples/wormhole_N300.yaml",
)


def shm_lock_files():
    return set(glob.glob(f"/dev/shm/{tt_umd.RobustMutex.SHM_FILE_PREFIX}*"))


# A lock is set up once per name in a process, and a simulated gateway's device id is the same for every gateway a
# process opens on the image, so each scenario runs in a fresh interpreter: a remote device an earlier scenario built
# would have set up the same locks as private and hidden a file this one should have created.
def run_in_fresh_interpreter(scenario):
    with concurrent.futures.ProcessPoolExecutor(
        max_workers=1, mp_context=multiprocessing.get_context("spawn")
    ) as executor:
        return executor.submit(scenario).result()


# Each scenario returns whether it built a remote device, and the lock files that appeared in /dev/shm meanwhile. The
# snapshot is taken after the gateway exists: its own host-wide locks are not what these tests are about.
def remote_device_from_coord():
    gateway = tt_umd.create_simulation_tt_device(os.environ["TT_UMD_SIMULATOR"])
    lock_files_before = shm_lock_files()
    remote = tt_umd.create_remote_tt_device_from_coord(
        gateway, rack=0, shelf=0, x=1, y=0, shared_across_processes=False
    )
    return remote.is_remote(), shm_lock_files() - lock_files_before


def remote_device_from_cluster_descriptor():
    gateway = tt_umd.create_simulation_tt_device(os.environ["TT_UMD_SIMULATOR"])
    with open(N300_DESCRIPTOR) as descriptor_file:
        cluster_descriptor = tt_umd.ClusterDescriptor.create_from_yaml_content(
            descriptor_file.read()
        )
    lock_files_before = shm_lock_files()
    # The N300 descriptor places chip 1 where wh_x2 models its Ethernet-only chip.
    remote = tt_umd.create_remote_tt_device(
        gateway, cluster_descriptor, 1, shared_across_processes=False
    )
    return remote.is_remote(), shm_lock_files() - lock_files_before


@unittest.skipUnless(SIMULATION_BUILT, "UMD was built without simulation support")
@unittest.skipUnless(os.environ.get("TT_UMD_SIMULATOR"), "TT_UMD_SIMULATOR is not set")
class TestSimulationRemoteDevice(unittest.TestCase):
    """Needs a multichip image with an Ethernet-only chip 1 at (x=1, y=0), such as ttsim's wh_x2.

    A simulated gateway lives in this process only, so its creator declares the remote chip's locks private, and
    nothing may outlive the process in /dev/shm.
    """

    def test_remote_device_declared_private_leaves_no_lock_file(self):
        self.assertEqual(
            run_in_fresh_interpreter(remote_device_from_coord), (True, set())
        )

    def test_remote_device_from_cluster_descriptor_declared_private_leaves_no_lock_file(
        self,
    ):
        self.assertEqual(
            run_in_fresh_interpreter(remote_device_from_cluster_descriptor),
            (True, set()),
        )


if __name__ == "__main__":
    unittest.main()
