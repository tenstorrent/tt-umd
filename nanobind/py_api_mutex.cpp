// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/string_view.h>
#include <nanobind/stl/unique_ptr.h>

#include <memory>
#include <tt-umd-utils/mutex_interface.hpp>
#include <tt-umd-utils/robust_mutex.hpp>
#include <tt-umd/tt_device/device_locks.hpp>
#include <tt-umd/utils/kmd_mutex.hpp>
#include <tt-umd/utils/mutex_type.hpp>

namespace nb = nanobind;
// Releases Python's Global Interpreter Lock (GIL) for the duration of the C++ call,
// allowing other Python threads to run in parallel while this binding executes. Pass
// release_gil() as a call guard to nb::class_::def() on methods that don't touch the
// Python interpreter (e.g. blocking device I/O), so callers can drive UMD concurrently
// from multiple Python threads.
using release_gil = nb::call_guard<nb::gil_scoped_release>;

using namespace tt::umd;

// Builds a ready-to-use lock, so that Python callers can neither use an uninitialized one nor initialize one twice.
// Owning it through unique_ptr until it is handed to Python keeps the destructor's cleanup if initialize() throws.
template <typename Mutex, typename... Args>
std::unique_ptr<Mutex> make_initialized(Args... args) {
    auto mutex = std::make_unique<Mutex>(args...);
    mutex->initialize();
    return mutex;
}

// Makes a lock usable in a with statement, which holds it for the block.
template <typename Mutex>
void def_context_manager(nb::class_<Mutex> &mutex_class) {
    mutex_class
        .def(
            "__enter__",
            [](nb::object self) {
                Mutex &mutex = nb::cast<Mutex &>(self);
                {
                    nb::gil_scoped_release no_gil;
                    mutex.lock();
                }
                return self;
            })
        .def(
            "__exit__",
            [](Mutex &self, nb::handle, nb::handle, nb::handle) { self.unlock(); },
            // The exception triple is None when the block exits normally, and nanobind rejects None
            // arguments unless they are declared to accept it.
            nb::arg("exc_type").none(),
            nb::arg("exc_value").none(),
            nb::arg("traceback").none(),
            release_gil());
}

void bind_device_locks(nb::module_ &m) {
    nb::enum_<MutexType>(m, "MutexType", "The locks UMD takes to serialize work on a device, or on the whole system.")
        .value("ARC_MSG", MutexType::ARC_MSG)
        .value("REMOTE_ARC_MSG", MutexType::REMOTE_ARC_MSG)
        .value("NON_MMIO", MutexType::NON_MMIO)
        .value("MEM_BARRIER", MutexType::MEM_BARRIER)
        .value("CREATE_ETH_MAP", MutexType::CREATE_ETH_MAP)
        .value("CHIP_IN_USE", MutexType::CHIP_IN_USE)
        .value("PCIE_DMA", MutexType::PCIE_DMA);

    nb::class_<DeviceMutex> device_mutex(
        m,
        "DeviceMutex",
        "A lock on one device. It is not recursive, and has to be unlocked by the thread that locked it. Use the "
        "object as a context manager so that it is always released.");
    device_mutex.def("lock", &DeviceMutex::lock, release_gil(), "Blocks until the lock is acquired.")
        .def(
            "try_lock",
            &DeviceMutex::try_lock,
            release_gil(),
            "Takes the lock if it is free and returns right away either way. Returns True if it was taken.")
        .def("unlock", &DeviceMutex::unlock, release_gil(), "Releases the lock.");
    def_context_manager(device_mutex);

    nb::class_<DeviceLocks>(m, "DeviceLocks", "The locks that serialize work on one device.")
        .def(
            "get_mutex",
            // By pointer, since nanobind copies what a guarded function returns by reference.
            [](DeviceLocks &self, MutexType mutex_type) { return &self.get_mutex(mutex_type); },
            nb::arg("mutex_type"),
            nb::rv_policy::reference_internal,
            release_gil(),
            "Returns the device's lock of the given type. Raises for a type the device does not serve, which includes "
            "every system wide one.");
}

void bind_mutex(nb::module_ &m) {
    // The base is bound so that the methods both backends share are defined once and so that a Python
    // caller can treat either backend as a lock without knowing which one it holds.
    nb::class_<LockOwner>(
        m, "LockOwner", "Who holds a lock, as far as its backend can tell. 0 stands for whichever it cannot identify.")
        .def_ro("pid", &LockOwner::pid)
        .def_ro("tid", &LockOwner::tid);

    nb::class_<MutexInterface> mutex_interface(
        m,
        "MutexInterface",
        "Common interface of UMD's cross-process locks. The lock is not recursive, and misuse (taking it twice from "
        "one thread, unlocking from a thread that does not hold it, unlocking twice) is not diagnosed: it may throw, "
        "be ignored, or block forever. Use the object as a context manager to avoid all three.");
    mutex_interface.def("lock", &MutexInterface::lock, release_gil(), "Blocks until the lock is acquired.")
        .def(
            "try_lock",
            &MutexInterface::try_lock,
            release_gil(),
            "Takes the lock if it is free and returns right away either way. Returns True if it was taken.")
        .def("unlock", &MutexInterface::unlock, release_gil(), "Releases the lock.")
        .def(
            "probe",
            &MutexInterface::probe,
            release_gil(),
            "Reports whether the lock is held, and never leaves it held. Returns None if it is free, otherwise the "
            "owning LockOwner. For inspecting a lock, "
            "not for deciding whether to take it: try_lock() does that.");
    def_context_manager(mutex_interface);

    nb::class_<RobustMutex, MutexInterface> robust_mutex(
        m,
        "RobustMutex",
        "A cross-process lock backed by a robust pthread mutex in a /dev/shm file. All participants must see the "
        "same /dev/shm. If the owning process dies, the next acquirer recovers the lock.");
    robust_mutex.def(nb::new_(&make_initialized<RobustMutex, std::string_view>), nb::arg("mutex_name"), release_gil());

    // Exposed so that callers can find (or clean up) the /dev/shm file backing a named mutex.
    robust_mutex.attr("SHM_FILE_PREFIX") = std::string(RobustMutex::SHM_FILE_PREFIX);

    nb::class_<KmdMutex, MutexInterface>(
        m,
        "KmdMutex",
        "A cross-process lock backed by a KMD resource lock on one local PCIe device. Any process that can open "
        "/dev/tenstorrent/<N> contends over it, with no filesystem sharing needed, but its scope is that one device. "
        "Threads of one process exclude each other even when they share a single KmdMutex. KMD does not report an "
        "owner, so probe() reports pid and tid 0 for a lock held through another handle.")
        .def(
            nb::new_(&make_initialized<KmdMutex, int, uint8_t>),
            nb::arg("pci_device_num"),
            nb::arg("lock_index"),
            release_gil(),
            "pci_device_num is N in /dev/tenstorrent/N, lock_index is the KMD resource lock index.");
}
