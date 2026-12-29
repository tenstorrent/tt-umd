#!/usr/bin/env python3
# SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
#
# SPDX-License-Identifier: Apache-2.0

"""Tests for Python bindings of UMD's cross-process locks.

The locking semantics themselves are covered by the C++ suites; these check that the bindings
expose them, and double as usage examples.
"""

import os
import uuid

import pytest
import tt_umd

# A lock index UMD itself never takes (it uses 16-21), and distinct from the one the C++ KmdMutex
# tests use, so the two suites cannot contend with each other.
TEST_KMD_LOCK_INDEX = 34

# The lock index UMD takes its MEM_BARRIER lock on.
MEM_BARRIER_KMD_LOCK_INDEX = 19


@pytest.fixture
def mutex_name():
    """A mutex name no other test or process uses, with its /dev/shm file removed afterwards.

    The name has to be unique because a leftover backing file from a previous run would carry over
    its lock state.
    """
    name = f"UMD_PY_TEST_MUTEX_{os.getpid()}_{uuid.uuid4().hex}"
    yield name
    shm_path = f"/dev/shm/{tt_umd.RobustMutex.SHM_FILE_PREFIX}{name}"
    if os.path.exists(shm_path):
        os.remove(shm_path)


def test_robust_mutex(mutex_name):
    mutex = tt_umd.RobustMutex(mutex_name)

    # A second object over the same name is another view of the same lock, as another process has.
    contender = tt_umd.RobustMutex(mutex_name)

    with mutex:
        owner = contender.probe()
        assert owner is not None, "A second view acquired a lock that was already held"
        assert owner.pid == os.getpid()
        assert owner.tid != 0

    assert contender.probe() is None, "Lock was not released"
    assert contender.try_lock(), "Probing a free lock left it held"
    contender.unlock()


def test_kmd_mutex():
    devices = tt_umd.PCIDevice.enumerate_devices()
    if not devices:
        pytest.skip("No /dev/tenstorrent device present")

    mutex = tt_umd.KmdMutex(devices[0], TEST_KMD_LOCK_INDEX)

    # A second handle on the same device lock is what another process looks like to KMD.
    contender = tt_umd.KmdMutex(devices[0], TEST_KMD_LOCK_INDEX)

    with mutex:
        assert (
            not contender.try_lock()
        ), "A second handle acquired a lock that was already held"
        owner = contender.probe()
        assert owner is not None, "A held lock was reported as free"
        assert (
            owner.pid == 0 and owner.tid == 0
        ), "A holder behind another handle should be unknown"

    assert contender.probe() is None, "Lock was not released"


def test_device_locks():
    devices = tt_umd.PCIDevice.enumerate_devices()
    if not devices:
        pytest.skip("No /dev/tenstorrent device present")

    device_locks = tt_umd.TTDevice.create(devices[0]).get_device_locks()

    # What another process taking the same device's lock works with.
    contender = tt_umd.KmdMutex(devices[0], MEM_BARRIER_KMD_LOCK_INDEX)

    with device_locks.get_mutex(tt_umd.MutexType.MEM_BARRIER):
        assert contender.probe() is not None, "The device's lock was not taken"

    assert contender.probe() is None, "Lock was not released"


def test_context_manager_releases_on_exception(mutex_name):
    mutex = tt_umd.RobustMutex(mutex_name)

    with pytest.raises(ValueError):
        with mutex:
            raise ValueError("propagates out of the with block")

    assert mutex.probe() is None, "Lock was not released while unwinding"


if __name__ == "__main__":
    pytest.main([__file__, "-v"])
