// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd-utils/robust_mutex.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/remote_communication_legacy_firmware.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/utils/kmd_mutex.hpp"
#include "tt-umd/utils/lock_manager.hpp"
#include "tt_device/firmware/wormhole_device_firmware.hpp"
#include "utils/lock_manager_internal.hpp"

using namespace tt::umd;

namespace {

// The lock name and the KMD lock index are what different processes agree on, so they are spelled out here rather than
// read back from LockManager: a change to either breaks serialization against processes built from another UMD
// version, and this test is what should notice.
constexpr uint8_t MEM_BARRIER_KMD_LOCK_INDEX = 19;

std::string mem_barrier_lock_name(int device_num) { return "MEM_BARRIER_" + std::to_string(device_num) + "_PCIe"; }

// A Wormhole gateway that is not simulated: no more than a remote chip's components need to be built on it. It offers
// neither a PCIe nor a JTAG interface, so its device type is undefined, as it is for Quasar silicon.
class NonSimulatedGatewayModel : public TTDeviceModel {
public:
    explicit NonSimulatedGatewayModel(int device_id) {
        ON_CALL(protocol_, get_mmio_id()).WillByDefault(::testing::Return(device_id));
    }

    DeviceProtocol* get_device_protocol() override { return &protocol_; }

    DeviceFirmware* get_device_firmware() override { return nullptr; }

    ArchitectureImplementation* get_architecture_impl() override { return &architecture_impl_; }

    SocArchDescriptor* get_soc_arch_descriptor() override { return nullptr; }

    SystemMemoryAllocator* get_system_memory_allocator() override { return nullptr; }

    RiscReset* get_risc_reset() override { return nullptr; }

    std::unique_ptr<IoWindow> create_io_window(TargetIoWindowConfig, HostIoWindowConfig, IoOrdering) override {
        return nullptr;
    }

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override { return nullptr; }

private:
    ::testing::NiceMock<test_utils::MockDeviceProtocol> protocol_;
    WormholeImplementation architecture_impl_;
};

constexpr tt::EthCoord REMOTE_CHIP_COORD{/*cluster_id=*/0, /*x=*/1, /*y=*/0, /*rack=*/0, /*shelf=*/0};

}  // namespace

// A chip specific lock on a PCIe device is held in KMD, and only there. Nothing takes the shared memory lock of the
// same name any more, so a process sharing only the device is what it serializes against.
TEST(TestLockManager, ChipSpecificPcieLockIsHeldInKmd) {
    std::vector<int> devices = PCIDevice::enumerate_devices();
    if (devices.empty()) {
        GTEST_SKIP() << "No /dev/tenstorrent device present";
    }
    const int device_num = devices.front();

    KmdMutex kmd_lock(device_num, MEM_BARRIER_KMD_LOCK_INDEX);
    kmd_lock.initialize();
    RobustMutex shm_lock(mem_barrier_lock_name(device_num));
    shm_lock.initialize();

    LockManager::initialize_mutex(MutexType::MEM_BARRIER, device_num, IODeviceType::PCIe);

    {
        auto lock = LockManager::acquire_mutex(MutexType::MEM_BARRIER, device_num, IODeviceType::PCIe);

        EXPECT_TRUE(kmd_lock.probe().has_value()) << "KMD resource lock should be held";
        EXPECT_FALSE(shm_lock.probe().has_value()) << "Shared memory lock should not be taken";
    }

    EXPECT_FALSE(kmd_lock.probe().has_value()) << "KMD resource lock should have been released";
}

// A device that presents a PCIe surface with no /dev/tenstorrent node behind it opts out of the KMD lock and gets a
// shared memory one instead. Two things have to hold for that to work, and neither needs hardware to check: setting
// the lock up must not reach for a KMD node, and the shared memory lock must be registered under the name
// acquire_mutex() looks a PCIe lock up by.
TEST(TestLockManager, ChipSpecificPcieLockCanOptOutOfKmd) {
    // A device number no hardware has, for two reasons. The registry keeps whichever lock was registered under a name
    // first, so sharing a number with the test above would hand this one that test's KMD lock instead. And it is what
    // makes the opt-out observable: taking a KMD lock here would have to open /dev/tenstorrent/250.
    constexpr int device_num = 250;

    RobustMutex shm_lock(mem_barrier_lock_name(device_num));
    shm_lock.initialize();

    ASSERT_NO_THROW(LockManager::initialize_mutex(
        MutexType::MEM_BARRIER, device_num, IODeviceType::PCIe, /* kmd_lock_available= */ false))
        << "Opting out should not open a KMD lock device";

    {
        auto lock = LockManager::acquire_mutex(MutexType::MEM_BARRIER, device_num, IODeviceType::PCIe);

        EXPECT_TRUE(shm_lock.probe().has_value())
            << "Shared memory lock should be held, under the name the KMD-backed path registers under";
    }

    EXPECT_FALSE(shm_lock.probe().has_value()) << "Shared memory lock should have been released";
}

// A chip specific lock set up as not shared across processes guards a device whose locks no other process takes, such
// as a chip simulated in this one. It must still exclude this process's threads, but must leave no file in /dev/shm:
// such a device is named after this process, so a file would outlive it with nothing left to use or remove it.
struct PrivateDeviceLockCase {
    std::string name;
    IODeviceType device_type;
    // A device id no hardware has, so for PCIe taking a KMD lock is observable: it would have to open
    // /dev/tenstorrent/<id>. Each test takes a mutex type of its own on it, since the registry keeps whichever lock was
    // registered under a name first and would otherwise hand a test another test's lock.
    int device_id;
    // The file a shared memory MEM_BARRIER lock on device_id would be backed by.
    std::string shm_file;
};

class TestLockManagerPrivateDevice : public ::testing::TestWithParam<PrivateDeviceLockCase> {};

TEST_P(TestLockManagerPrivateDevice, LockLeavesNoSharedMemoryFile) {
    const auto& param = GetParam();
    const std::string& shm_file = param.shm_file;
    // Clears a file an earlier failing run may have left. The error is ignored: in sticky /dev/shm a file another user
    // left cannot be removed, and then the check below rightly fails.
    std::error_code ignored;
    std::filesystem::remove(shm_file, ignored);

    ASSERT_NO_THROW(initialize_chip_mutex(
        MutexType::MEM_BARRIER, param.device_id, param.device_type, /*shared_across_processes=*/false))
        << "A private lock should not open a KMD lock device";
    {
        auto lock = LockManager::acquire_mutex(MutexType::MEM_BARRIER, param.device_id, param.device_type);
        ASSERT_TRUE(lock.owns_lock());
    }

    EXPECT_FALSE(std::filesystem::exists(shm_file)) << shm_file << " should not have been created";
}

TEST_P(TestLockManagerPrivateDevice, LockExcludesAnotherThread) {
    const auto& param = GetParam();
    initialize_chip_mutex(
        MutexType::CHIP_IN_USE, param.device_id, param.device_type, /*shared_across_processes=*/false);

    {
        auto held = LockManager::acquire_mutex(MutexType::CHIP_IN_USE, param.device_id, param.device_type);
        ASSERT_TRUE(held.owns_lock());
        const pid_t holder_tid = static_cast<pid_t>(syscall(SYS_gettid));

        std::thread contender([&param, holder_tid] {
            auto lock = LockManager::try_acquire_mutex(MutexType::CHIP_IN_USE, param.device_id, param.device_type);
            EXPECT_FALSE(lock.owns_lock()) << "A lock held by another thread should not have been acquired";

            const auto owner = LockManager::probe_mutex(MutexType::CHIP_IN_USE, param.device_id, param.device_type);
            ASSERT_TRUE(owner.has_value()) << "probe_mutex() should report the lock as held";
            EXPECT_EQ(owner->pid, getpid()) << "The lock should be reported as held by this process";
            EXPECT_EQ(owner->tid, holder_tid) << "The lock should be reported as held by the thread that took it";
        });
        contender.join();
    }

    auto relock = LockManager::try_acquire_mutex(MutexType::CHIP_IN_USE, param.device_id, param.device_type);
    EXPECT_TRUE(relock.owns_lock()) << "The lock should have been released when it went out of scope";
}

TEST_P(TestLockManagerPrivateDevice, ProbeReportsAFreeLockAsFree) {
    const auto& param = GetParam();
    initialize_chip_mutex(MutexType::PCIE_DMA, param.device_id, param.device_type, /*shared_across_processes=*/false);

    EXPECT_FALSE(LockManager::probe_mutex(MutexType::PCIE_DMA, param.device_id, param.device_type).has_value())
        << "A lock nobody holds should be reported as free";

    // Probing must not leave the lock taken behind it.
    auto lock = LockManager::try_acquire_mutex(MutexType::PCIE_DMA, param.device_id, param.device_type);
    EXPECT_TRUE(lock.owns_lock()) << "A probed free lock should still be free to take";
}

// Probing only inspects the lock, so even the thread holding it may ask, and still holds it afterwards.
TEST_P(TestLockManagerPrivateDevice, HolderCanProbeItsOwnLock) {
    const auto& param = GetParam();
    initialize_chip_mutex(MutexType::NON_MMIO, param.device_id, param.device_type, /*shared_across_processes=*/false);

    auto held = LockManager::acquire_mutex(MutexType::NON_MMIO, param.device_id, param.device_type);
    ASSERT_TRUE(held.owns_lock());

    const auto owner = LockManager::probe_mutex(MutexType::NON_MMIO, param.device_id, param.device_type);
    ASSERT_TRUE(owner.has_value()) << "The holder should see its own lock as held";
    EXPECT_EQ(owner->pid, getpid());
    EXPECT_EQ(owner->tid, static_cast<pid_t>(syscall(SYS_gettid)));

    std::thread contender([&param] {
        auto lock = LockManager::try_acquire_mutex(MutexType::NON_MMIO, param.device_id, param.device_type);
        EXPECT_FALSE(lock.owns_lock()) << "Probing should not have released the lock";
    });
    contender.join();
}

INSTANTIATE_TEST_SUITE_P(
    TestLockManager,
    TestLockManagerPrivateDevice,
    ::testing::Values(
        // A simulated device presents a PCIe surface, so its type alone cannot say it is private.
        PrivateDeviceLockCase{"Pcie", IODeviceType::PCIe, 270, "/dev/shm/TT_UMD_LOCK.MEM_BARRIER_270_PCIe"},
        PrivateDeviceLockCase{"Jtag", IODeviceType::JTAG, 271, "/dev/shm/TT_UMD_LOCK.MEM_BARRIER_271_JTAG"},
        PrivateDeviceLockCase{
            "Undefined", IODeviceType::UNDEFINED, 272, "/dev/shm/TT_UMD_LOCK.MEM_BARRIER_272_Undefined"}),
    [](const ::testing::TestParamInfo<PrivateDeviceLockCase>& info) { return info.param.name; });

// A chip specific lock set up as shared across processes is the one LockManager::initialize_mutex() sets up: on a JTAG
// device that is the shared memory lock, which another process contends with by name.
TEST(TestLockManager, SharedChipLockIsHeldInSharedMemory) {
    // A device id no other test here registers, so the registry hands back this test's lock.
    constexpr int device_id = 274;

    RobustMutex shm_lock("MEM_BARRIER_274_JTAG");
    shm_lock.initialize();

    initialize_chip_mutex(MutexType::MEM_BARRIER, device_id, IODeviceType::JTAG, /*shared_across_processes=*/true);
    {
        auto lock = LockManager::acquire_mutex(MutexType::MEM_BARRIER, device_id, IODeviceType::JTAG);

        EXPECT_TRUE(shm_lock.probe().has_value())
            << "Shared memory lock should be held, so that other processes serialize against it";
    }

    EXPECT_FALSE(shm_lock.probe().has_value()) << "Shared memory lock should have been released";
}

// Other processes reach a chip behind a gateway this process does not simulate, so they must be able to contend for the
// lock on remote traffic: it is the shared memory lock of the gateway's name.
TEST(TestLockManager, RemoteTrafficLockIsSharedWhenGatewayIsNotSimulated) {
    RobustMutex shm_lock("NON_MMIO_275_Undefined");
    shm_lock.initialize();

    TTDevice gateway(std::make_unique<NonSimulatedGatewayModel>(/*device_id=*/275));
    RemoteCommunicationLegacyFirmware remote_communication(&gateway, REMOTE_CHIP_COORD);
    {
        auto lock = LockManager::acquire_mutex(MutexType::NON_MMIO, 275, IODeviceType::UNDEFINED);

        EXPECT_TRUE(shm_lock.probe().has_value()) << "Shared memory lock should be held";
    }

    EXPECT_FALSE(shm_lock.probe().has_value()) << "Shared memory lock should have been released";
}

// The same holds for the lock on messages to the remote chip's ARC.
TEST(TestLockManager, RemoteArcMessageLockIsSharedWhenGatewayIsNotSimulated) {
    RobustMutex shm_lock("REMOTE_ARC_MSG_276_Undefined");
    shm_lock.initialize();

    TTDevice gateway(std::make_unique<NonSimulatedGatewayModel>(/*device_id=*/276));
    RemoteCommunicationLegacyFirmware remote_communication(&gateway, REMOTE_CHIP_COORD);
    ::testing::NiceMock<test_utils::MockDeviceProtocol> remote_protocol;
    ON_CALL(remote_protocol, get_mmio_id()).WillByDefault(::testing::Return(276));
    ::testing::NiceMock<test_utils::MockRemoteInterface> remote_interface;
    ON_CALL(remote_interface, get_remote_communication()).WillByDefault(::testing::Return(&remote_communication));
    WormholeImplementation architecture_impl;
    const WormholeDeviceFirmware firmware(
        &remote_protocol, /*pcie_interface=*/nullptr, &remote_interface, &architecture_impl);
    {
        auto lock = LockManager::acquire_mutex(MutexType::REMOTE_ARC_MSG, 276, IODeviceType::UNDEFINED);

        EXPECT_TRUE(shm_lock.probe().has_value()) << "Shared memory lock should be held";
    }

    EXPECT_FALSE(shm_lock.probe().has_value()) << "Shared memory lock should have been released";
}

// A private PCIe lock is backed by this process alone, so taking and probing it must work with no KMD device behind
// the id: a simulated device has none.
TEST(TestLockManager, PrivatePcieLockNeedsNoKmdDevice) {
    // No hardware has this id, so anything that opened its KMD node would throw.
    ASSERT_FALSE(std::filesystem::exists("/dev/tenstorrent/273"));
    ASSERT_NO_THROW(
        initialize_chip_mutex(MutexType::ARC_MSG, 273, IODeviceType::PCIe, /*shared_across_processes=*/false));

    {
        std::unique_lock<MutexInterface> lock;
        ASSERT_NO_THROW(lock = LockManager::acquire_mutex(MutexType::ARC_MSG, 273, IODeviceType::PCIe));
        EXPECT_TRUE(lock.owns_lock());
    }

    std::optional<LockOwner> owner;
    ASSERT_NO_THROW(owner = LockManager::probe_mutex(MutexType::ARC_MSG, 273, IODeviceType::PCIe));
    EXPECT_FALSE(owner.has_value()) << "The released lock should be reported as free";
}

// try_acquire_mutex() takes the lock when it is free and hands back a lock owning it, so that a
// caller can tell the two apart with owns_lock() and does not have to wait to find out. A lock on a
// JTAG device is backed by shared memory alone, so this needs no hardware.
TEST(TestLockManager, TryAcquireTakesAFreeLockAndReportsAHeldOne) {
    // A device id no test hardware uses, so a stale lock file cannot make this test look wrong.
    constexpr int UNUSED_DEVICE_ID = 4242;
    LockManager::initialize_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::JTAG);

    {
        auto lock = LockManager::try_acquire_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::JTAG);
        ASSERT_TRUE(lock.owns_lock()) << "A free lock should have been acquired";

        RobustMutex same_lock("MEM_BARRIER_" + std::to_string(UNUSED_DEVICE_ID) + "_JTAG");
        same_lock.initialize();
        EXPECT_TRUE(same_lock.probe().has_value()) << "Lock should be held";
    }

    // Leaving the scope released it, so it can be taken again. Anything short of owning exactly what
    // try_lock() acquired - locking a second time, or not owning it at all - shows up here.
    auto relock = LockManager::try_acquire_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::JTAG);
    EXPECT_TRUE(relock.owns_lock()) << "The lock should have been released when it went out of scope";
}

// A lock already held is reported as busy rather than waited for.
TEST(TestLockManager, TryAcquireDoesNotWaitForAHeldLock) {
    constexpr int UNUSED_DEVICE_ID = 4243;
    LockManager::initialize_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::JTAG);

    auto held = LockManager::acquire_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::JTAG);
    ASSERT_TRUE(held.owns_lock());

    // Asked from another thread, since that is the contention a caller actually runs into.
    std::thread contender([] {
        const auto start = std::chrono::steady_clock::now();
        auto lock = LockManager::try_acquire_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::JTAG);
        const auto elapsed = std::chrono::steady_clock::now() - start;

        EXPECT_FALSE(lock.owns_lock()) << "A held lock should not have been acquired";
        EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 100)
            << "try_acquire_mutex() should return without waiting for the lock";
    });
    contender.join();
}
