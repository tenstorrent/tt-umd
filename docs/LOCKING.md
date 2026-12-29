# UMD locking backends

UMD provides two cross-process lock implementations. They expose the same small interface
(`initialize()`, `lock()`, `try_lock()`, `unlock()`, `probe()`, gathered in `MutexInterface`) and
meet the C++ `Lockable` requirement, so they work with `std::lock_guard` / `std::unique_lock` and can be
swapped for one another. They differ in *how* processes find each other and in the performance/robustness trade-off.

| Backend | Mechanism | Coordination requires | Lock/unlock cost | Crash-robust | Scope |
|---|---|---|---|---|---|
| `RobustMutex` | pthread robust mutex in a `/dev/shm` file | shared `/dev/shm` | fastest — userspace fast path, no syscall when uncontended | yes (`EOWNERDEAD` recovery) | any name |
| `KmdMutex` | KMD resource lock via `ioctl` | shared access to `/dev/tenstorrent/<N>` | slower — an `ioctl` on every lock and unlock | yes (released on fd close / process death) | a single silicon device |

## RobustMutex

A robust pthread mutex living in a shared-memory (`/dev/shm`) file. Because the mutex is in shared
memory, the uncontended `lock()`/`unlock()` path is pure userspace (a futex that never enters the
kernel), which makes it the **faster** of the two. It is robust: if the owning process dies, the
next acquirer recovers the mutex (`EOWNERDEAD` → `pthread_mutex_consistent`).

Cost: it requires every participant to see the **same `/dev/shm`**. Processes in separate containers
must share `/dev/shm` explicitly. It also carries the most implementation complexity (shared-memory
layout, pthread-version assumptions, dead-owner recovery).

## KmdMutex

A lock backed by the kernel-mode driver's resource locks, driven through tt-kmd-lib's `tt_lock_*`
API (`TENSTORRENT_IOCTL_LOCK_CTL` under the hood). It is
**slower** than `RobustMutex` because every operation is a (custom) `ioctl` syscall, with no userspace
fast path. The ioctl set used exposes only a non-blocking acquire, so a contended `lock()` polls once a
millisecond rather than waiting efficiently in the kernel (this also avoids KMD's blocking-acquire
path, which has had a deadlock against device reset).

Its distinguishing property: it needs **no filesystem sharing beyond the device itself**. The lock
lives in the driver, keyed by the device and a lock index, so any process that can open
`/dev/tenstorrent/<N>` contends over the same lock — across containers and mount namespaces, with no
`/dev/shm` to share. The lock is released automatically on fd close / process death.

Unlike `RobustMutex`, it carries no TSAN annotations, so data guarded only by a `KmdMutex` is
reported as racing under a TSAN build.

Limitation: the lock is **tied to a single silicon device**. There is no global lock spanning
devices, and a remote chip reachable through more than one local gateway cannot be serialized by a
single KMD lock (each gateway has its own independent lock table). Indices `0..15` are reserved by
convention for ERISC cores; use higher indices for general coordination.

## Choosing

- Hot, fine-grained locks taken in inner loops, where a shared `/dev/shm` exists → `RobustMutex` (the
  userspace fast path matters).
- Coordination **without** a shared filesystem (e.g. across containers that only share the device) →
  `KmdMutex`, accepting the per-device scope.

`LockManager` makes this choice for UMD's own locks: a chip specific lock on a PCIe device uses
`KmdMutex`, so that processes sharing only the device still serialize. System wide locks and locks on
a JTAG device use `RobustMutex`, since a KMD resource lock exists only per local PCIe device.

## Device locks

Code working with a `TTDevice` takes that device's locks from its `DeviceLocks`
(`TTDevice::get_device_locks()`), a component every `TTDeviceModel` provides. It hands them out as
`DeviceMutex`, which has only the `Lockable` operations and lives as long as the device. The model picks the
backend its device can hold locks in: a silicon PCIe device's locks are `KmdMutex`es, while a
simulated device has no KMD device behind it and gets `RobustMutex`es. A remote device hands out the
locks of the local device it is reached through, since that is where its traffic contends.

All locking of a device goes through its `DeviceLocks`. A model from outside UMD may bring locks of
its own, and code that took the device's lock from `LockManager` instead would not exclude it.

`LockManager` remains for system wide locks and for tools that name a device without having a
`TTDevice`. For UMD's own models both draw from the same per-process registry, so a lock is set up once
however it is reached.

## Benchmark

Relative performance can be measured with the locks microbenchmark
(`tests/microbenchmark/host_benchmark/test_locks.cpp`):

It is built as its own executable (`umd_locks_benchmark`), separate from the regular
`umd_microbenchmark`, since it is a one-off comparison rather than a routine benchmark:

```bash
cmake --preset tests
cmake --build --preset tests --target umd_locks_benchmark
./build/test/umd/microbenchmark/umd_locks_benchmark
```

It reports initialize, single-thread lock/unlock, contended `probe`, and multi-threaded
contended throughput per backend. `KmdMutex` cases are skipped when no device is present.
