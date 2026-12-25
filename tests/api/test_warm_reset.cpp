// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "tests/test_utils/device_test_utils.hpp"
#include "tests/test_utils/multi_process_event.hpp"
#include "tests/test_utils/pipe_communication.hpp"
#include "tests/test_utils/process_utils.hpp"
#include "tests/test_utils/test_api_common.hpp"
#include "tt-umd-utils/internal/host.hpp"
#include "tt-umd-workload/chip/chip.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/api/tt-umd/warm_reset.hpp"
#include "tt-umd/api/tt-umd/warm_reset_with_recovery.hpp"
#include "tt-umd/arch/architecture_registers.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/kmd_mutex.hpp"

using namespace tt;
using namespace tt::umd;

// Small helper function to check if the ipmitool is ready.
bool is_ipmitool_ready() {
    if (system("which ipmitool > /dev/null 2>&1") != 0) {
        std::cout << "ipmitool executable not found." << std::endl;
        return false;
    }

    if ((access("/dev/ipmi0", F_OK) != 0) && (access("/dev/ipmi/0", F_OK) != 0) &&
        (access("/dev/ipmidev/0", F_OK) != 0)) {
        std::cout << "IPMI device file not found (/dev/ipmi0, /dev/ipmi/0, or /dev/ipmidev/0)." << std::endl;
        return false;
    }

    if (system("timeout 2 ipmitool power status > /dev/null 2>&1") != 0) {
        std::cout << "ipmitool power status command failed." << std::endl;
        return false;
    }

    return true;
}

// BAR0 address of the ARC scratch register these tests use to prove a reset happened.
static uint32_t arc_scratch_2_bar_address(TTDevice* tt_device) {
    const ArchitectureRegisters registers = get_architecture_registers(tt_device->get_arch());
    return registers.arc_apb_bar0_offset + registers.arc_reset_scratch_2_offset;
}

TEST(WarmResetTest, GalaxyWarmResetScratch) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    static constexpr uint32_t DEFAULT_VALUE_IN_SCRATCH_REGISTER = 0;

    if (!is_galaxy_configuration(cluster.get())) {
        GTEST_SKIP() << "Only galaxy test configuration.";
    }

    auto arch = cluster->get_cluster_description()->get_arch();
    if (arch != tt::ARCH::WORMHOLE_B0) {
        GTEST_SKIP() << "Only test Wormhole architecture for Galaxy UBB reset.";
    }

    if (!is_ipmitool_ready()) {
        GTEST_SKIP() << "Only test warm reset on systems that have the ipmi tool.";
    }

    static constexpr uint32_t write_test_data = 0xDEADBEEF;

    for (auto& chip_id : cluster->get_target_mmio_device_ids()) {
        auto tt_device = cluster->get_chip(chip_id)->get_tt_device();
        tt_device->get_pcie_interface()->bar_write32(arc_scratch_2_bar_address(tt_device), write_test_data);
    }

    WarmResetWithRecovery::ubb_warm_reset();

    cluster.reset();

    cluster = test_utils::make_default_test_cluster();

    for (auto& chip_id : cluster->get_target_mmio_device_ids()) {
        auto tt_device = cluster->get_chip(chip_id)->get_tt_device();

        auto read_test_data = tt_device->get_pcie_interface()->bar_read32(arc_scratch_2_bar_address(tt_device));

        EXPECT_NE(write_test_data, read_test_data);
        EXPECT_EQ(DEFAULT_VALUE_IN_SCRATCH_REGISTER, read_test_data);
    }
}

TEST(WarmResetTest, ClusterWarmReset) {
    if constexpr (utils::is_arm_platform()) {
        if (!utils::is_ampereone()) {
            GTEST_SKIP() << "Warm reset is not supported on this ARM platform.";
        }
    }
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    if (is_galaxy_configuration(cluster.get())) {
        GTEST_SKIP() << "Skipping test calling warm_reset() on Galaxy configurations.";
    }

    auto arch = cluster->get_tt_device(0)->get_arch();
    if (arch == tt::ARCH::WORMHOLE_B0) {
        GTEST_SKIP()
            << "This test intentionally hangs the NOC. On Wormhole, this can cause a severe failure where even a warm "
               "reset does not recover the device, requiring a watchdog-triggered reset for recovery.";
    }

    std::vector<uint8_t> data{1, 2, 3, 4, 5, 6, 7, 8};
    std::vector<uint8_t> zero_data(data.size(), 0);
    std::vector<uint8_t> readback_data(data.size(), 0);

    // send data to core 15, 15 which will hang the NOC
    auto hanged_chip_id = *cluster->get_target_device_ids().begin();
    auto hanged_tt_device = cluster->get_chip(hanged_chip_id)->get_tt_device();
    hanged_tt_device->write_data(data.data(), xy_pair{15, 15}, 0, data.size());

    // TODO: Remove this check when it is figured out why there is no hang detected on Blackhole.
    if (arch == tt::ARCH::WORMHOLE_B0) {
        EXPECT_THROW(hanged_tt_device->is_bus_hung(), std::runtime_error);
    }

    WarmResetWithRecovery::warm_reset();

    cluster.reset();

    cluster = test_utils::make_default_test_cluster();

    EXPECT_FALSE(cluster->get_target_device_ids().empty()) << "No chips present after reset.";

    // TODO: Comment this out after finding out how to detect hang reads on
    // EXPECT_NO_THROW(cluster->get_chip(0)->get_tt_device()->is_bus_hung());.

    auto chip_ids = cluster->get_target_device_ids();
    for (auto& chip_id : chip_ids) {
        auto tensix_cores = cluster->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX);

        for (const CoreCoord& tensix_core : tensix_cores) {
            RiscType select_all_tensix_riscv_cores{RiscType::ALL_TENSIX};

            // Set all riscs to reset state.
            cluster->assert_risc_reset(chip_id, tensix_core, select_all_tensix_riscv_cores);

            cluster->l1_membar(chip_id, {tensix_core});

            // Zero out first 8 bytes on L1.
            cluster->write_to_device(zero_data.data(), zero_data.size(), chip_id, tensix_core, SAFE_IO_L1_ADDRESS);

            cluster->write_to_device(data.data(), data.size(), chip_id, tensix_core, SAFE_IO_L1_ADDRESS);

            cluster->read_from_device(
                readback_data.data(), chip_id, tensix_core, SAFE_IO_L1_ADDRESS, readback_data.size());

            ASSERT_EQ(data, readback_data);
        }
    }
}

// A reset leaves a KMD lock recorded against the stale handle that held it, and only closing that handle gives it
// back. Probing through that handle after the reset must therefore leave the lock held.
TEST(WarmResetTest, KmdLockProbedAfterResetStaysHeld) {
    if constexpr (utils::is_arm_platform()) {
        if (!utils::is_ampereone()) {
            GTEST_SKIP() << "Warm reset is not supported on this ARM platform.";
        }
    }
    {
        std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
        if (cluster->get_target_device_ids().empty()) {
            GTEST_SKIP() << "No chips present on the system.";
        }
        if (is_galaxy_configuration(cluster.get())) {
            GTEST_SKIP() << "Skipping test calling warm_reset() on Galaxy configurations.";
        }
    }

    // Test-only index, kept away from the ones UMD takes on a real device.
    constexpr uint8_t TEST_KMD_LOCK_INDEX = 33;
    const int device_num = PCIDevice::enumerate_devices().front();

    KmdMutex holder(device_num, TEST_KMD_LOCK_INDEX);
    holder.initialize();
    ASSERT_TRUE(holder.try_lock());

    ASSERT_TRUE(WarmResetWithRecovery::warm_reset()) << "Warm reset failed";

    EXPECT_TRUE(holder.probe().has_value()) << "The lock held across the reset was reported as free";

    KmdMutex contender(device_num, TEST_KMD_LOCK_INDEX);
    contender.initialize();
    EXPECT_FALSE(contender.try_lock()) << "Probing after the reset gave the lock back";

    holder.unlock();
    EXPECT_TRUE(contender.try_lock()) << "Unlocking after the reset did not give the lock back";
    contender.unlock();
}

// The *_WITH_UNMATCHED methods append entries that name no device to the request; those entries are skipped and the
// devices the request does name are still reset.
enum class WarmResetMethod { PCI_DEVICE_IDS, CHIP_IDS, PCI_BDFS, CHIP_IDS_WITH_UNMATCHED, PCI_BDFS_WITH_UNMATCHED };

namespace {

std::vector<int> mmio_chip_ids(Cluster* cluster) {
    const auto& mmio_ids = cluster->get_target_mmio_device_ids();
    return {mmio_ids.begin(), mmio_ids.end()};
}

std::vector<std::string> all_pci_bdfs() {
    std::vector<std::string> pci_bdfs;
    for (const auto& [id, info] : PCIDevice::enumerate_devices_info()) {
        pci_bdfs.push_back(info.pci_bdf);
    }
    return pci_bdfs;
}

}  // namespace

class ClusterWarmResetScratchMethodTest : public testing::TestWithParam<WarmResetMethod> {};

TEST_P(ClusterWarmResetScratchMethodTest, ClusterWarmResetScratch) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    if (cluster->get_target_device_ids().empty()) {
        GTEST_SKIP() << "No chips present on the system. Skipping test.";
    }

    if (is_galaxy_configuration(cluster.get())) {
        GTEST_SKIP() << "Skipping test calling warm_reset() on Galaxy configurations.";
    }

    uint32_t write_test_data = 0xDEADBEEF;

    auto chip_id = *cluster->get_target_mmio_device_ids().begin();
    auto tt_device = cluster->get_chip(chip_id)->get_tt_device();

    tt_device->get_pcie_interface()->bar_write32(arc_scratch_2_bar_address(tt_device), write_test_data);

    switch (GetParam()) {
        case WarmResetMethod::PCI_DEVICE_IDS:
            WarmResetWithRecovery::warm_reset();
            break;
        case WarmResetMethod::CHIP_IDS:
            WarmResetWithRecovery::warm_reset_chip_id(mmio_chip_ids(cluster.get()));
            break;
        case WarmResetMethod::PCI_BDFS:
            WarmResetWithRecovery::warm_reset_pci_bdfs(all_pci_bdfs());
            break;
        case WarmResetMethod::CHIP_IDS_WITH_UNMATCHED: {
            std::vector<int> chip_ids = mmio_chip_ids(cluster.get());
            chip_ids.push_back(-1);
            chip_ids.push_back(1000);
            ASSERT_TRUE(WarmReset::warm_reset_chip_id(chip_ids));
            break;
        }
        case WarmResetMethod::PCI_BDFS_WITH_UNMATCHED: {
            std::vector<std::string> pci_bdfs = all_pci_bdfs();
            pci_bdfs.push_back("0000:ff:1f.7");
            ASSERT_TRUE(WarmReset::warm_reset_pci_bdfs(pci_bdfs));
            break;
        }
    }

    cluster.reset();

    cluster = test_utils::make_default_test_cluster();
    chip_id = *cluster->get_target_device_ids().begin();
    tt_device = cluster->get_chip(chip_id)->get_tt_device();

    auto read_test_data = tt_device->get_pcie_interface()->bar_read32(arc_scratch_2_bar_address(tt_device));

    EXPECT_NE(write_test_data, read_test_data);
}

INSTANTIATE_TEST_SUITE_P(
    WarmResetMethods,
    ClusterWarmResetScratchMethodTest,
    testing::Values(
        WarmResetMethod::PCI_DEVICE_IDS,
        WarmResetMethod::CHIP_IDS,
        WarmResetMethod::PCI_BDFS,
        WarmResetMethod::CHIP_IDS_WITH_UNMATCHED,
        WarmResetMethod::PCI_BDFS_WITH_UNMATCHED),
    [](const testing::TestParamInfo<WarmResetMethod>& info) {
        switch (info.param) {
            case WarmResetMethod::PCI_DEVICE_IDS:
                return "PCIDeviceIDs";
            case WarmResetMethod::CHIP_IDS:
                return "ChipIDs";
            case WarmResetMethod::PCI_BDFS:
                return "PCIBDFs";
            case WarmResetMethod::CHIP_IDS_WITH_UNMATCHED:
                return "ChipIDsWithUnmatched";
            case WarmResetMethod::PCI_BDFS_WITH_UNMATCHED:
                return "PCIBDFsWithUnmatched";
        }
        return "Unknown";
    });

class WarmResetNotificationTest : public ::testing::Test {
public:
    static int run_child_monitor_logic(
        std::chrono::seconds process_pre_notification_wait_time = std::chrono::seconds(4),
        std::chrono::seconds process_post_notification_wait_time = std::chrono::seconds(4),
        const std::function<void()>& on_started = nullptr) {
        std::promise<void> pre_reset_promise;
        std::promise<void> post_reset_promise;
        auto pre_future = pre_reset_promise.get_future();
        auto post_future = post_reset_promise.get_future();

        bool success = WarmResetCommunication::Monitor::start_monitoring(
            [&]() { pre_reset_promise.set_value(); }, [&]() { post_reset_promise.set_value(); });

        if (!success) {
            return 1;
        }

        // Used only in WarmResetProcessWaitTest for testing unfulfilled promises.
        if (on_started) {
            on_started();
        }

        // Wait for PRE.
        if (pre_future.wait_for(process_pre_notification_wait_time) != std::future_status::ready) {
            return 101;  // Code 101: Pre Timeout
        }

        // Wait for POST.
        if (post_future.wait_for(process_post_notification_wait_time) != std::future_status::ready) {
            return 102;  // Code 102: Post Timeout
        }

        return 0;  // Success
    }

protected:
    void SetUp() override {
        // Clean the slate before every test.
        std::error_code ec;
        std::filesystem::remove_all(WarmResetCommunication::LISTENER_DIR, ec);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(WarmResetCommunication::LISTENER_DIR, ec);
    }

    void wait_for_socket_state(int pid, bool should_exist) {
        std::string socket_name = "client_" + std::to_string(pid) + ".sock";
        std::filesystem::path socket_path = std::filesystem::path(WarmResetCommunication::LISTENER_DIR) / socket_name;

        int retries = 50;  // Wait up to 500ms.
        while (retries--) {
            bool currently_exists = std::filesystem::exists(socket_path);

            // If the current state matches the desired state, we are done.
            if (currently_exists == should_exist) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        FAIL() << "Timeout waiting for socket " << socket_path << " to "
               << (should_exist ? "appear (Creation)" : "vanish (Removal)");
    }
};

class WarmResetTimingTest : public WarmResetNotificationTest, public testing::WithParamInterface<int> {};

INSTANTIATE_TEST_SUITE_P(
    TimeoutScenarios,
    WarmResetTimingTest,
    ::testing::Values(
        100,  // Case 1: Fast (No Timeout)
        2000  // Case 2: Slow (Timeout)
        ),
    [](const testing::TestParamInfo<int>& info) {
        return info.param == 100 ? "FastSequence" : "SlowSequenceWithTimeout";
    });

TEST_P(WarmResetTimingTest, MultiProcess) {
    auto constexpr NUM_CHILDREN = 5;
    std::vector<pid_t> child_pids;

    for (int i = 0; i < NUM_CHILDREN; ++i) {
        pid_t pid = fork();
        if (pid == 0) {
            int result = WarmResetNotificationTest::run_child_monitor_logic();
            _exit(result);
        }
        ASSERT_GT(pid, 0);
        child_pids.push_back(pid);
    }

    // Allow startup of processes.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    std::chrono::milliseconds sleep_duration_ms = std::chrono::milliseconds(GetParam());

    WarmResetCommunication::Notifier::notify_all_listeners_pre_reset(std::chrono::milliseconds(1000));
    std::this_thread::sleep_for(sleep_duration_ms);
    WarmResetCommunication::Notifier::notify_all_listeners_post_reset();

    // Verify.
    for (pid_t pid : child_pids) {
        int status;
        waitpid(pid, &status, 0);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
    }
}

TEST_F(WarmResetNotificationTest, NotifierIgnoresStaleSockets) {
    std::error_code ec;
    std::filesystem::create_directories(WarmResetCommunication::LISTENER_DIR, ec);

    // Create a fake socket file (just a regular empty file, or a bound socket with no listener)
    // Let's make it tricky: A file that looks like a socket name but is just a file.
    std::string fake_socket = std::string(WarmResetCommunication::LISTENER_DIR) + "/client_99999.sock";
    std::ofstream ofs(fake_socket);
    ofs.close();

    // Run Notifier
    // If code is fragile, this might throw an exception or hang.
    EXPECT_NO_THROW(
        { WarmResetCommunication::Notifier::notify_all_listeners_pre_reset(std::chrono::milliseconds(100)); });

    EXPECT_NO_THROW({ WarmResetCommunication::Notifier::notify_all_listeners_post_reset(); });
}

TEST_F(WarmResetNotificationTest, ResilientToClientFailure) {
    pid_t good_pid = fork();
    if (good_pid == 0) {
        // This client behaves nicely.
        _exit(run_child_monitor_logic());
    }

    pid_t bad_pid = fork();
    if (bad_pid == 0) {
        // This client starts monitoring but then crashes/exits immediately
        // leaving a valid socket file but no process reading it.
        WarmResetCommunication::Monitor::start_monitoring([]() {}, []() {});
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        _exit(1);  // Die unexpectedly
    }

    // Give time for setup and for bad_pid to die.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // The Bad PID's socket is likely still there (OS cleanup might lag or file persists),
    // but connection will be refused. Notifier must survive.
    WarmResetCommunication::Notifier::notify_all_listeners_pre_reset(std::chrono::milliseconds(500));
    WarmResetCommunication::Notifier::notify_all_listeners_post_reset();

    // Verify Good PID succeeded.
    int status;
    waitpid(good_pid, &status, 0);
    EXPECT_EQ(WEXITSTATUS(status), 0);

    // Cleanup bad pid (already dead).
    waitpid(bad_pid, &status, 0);
}

TEST_F(WarmResetNotificationTest, MonitorCanRestart) {
    bool first_valid_start = WarmResetCommunication::Monitor::start_monitoring([]() {}, []() {});
    ASSERT_TRUE(first_valid_start);

    wait_for_socket_state(getpid(), true);

    bool double_start = WarmResetCommunication::Monitor::start_monitoring([]() {}, []() {});
    ASSERT_FALSE(double_start);

    WarmResetCommunication::Monitor::stop_monitoring();

    wait_for_socket_state(getpid(), false);

    bool second_valid_start = WarmResetCommunication::Monitor::start_monitoring([]() {}, []() {});
    ASSERT_TRUE(second_valid_start);

    wait_for_socket_state(getpid(), true);

    WarmResetCommunication::Monitor::stop_monitoring();
}

struct TimeoutParams {
    std::chrono::milliseconds pre_wait;
    std::chrono::milliseconds post_wait;
    int expected_rc;
    bool should_trigger_pre;  // Needed to reach the "Post" check
};

class WarmResetProcessWaitTest : public WarmResetNotificationTest, public testing::WithParamInterface<TimeoutParams> {
    void TearDown() override {
        WarmResetCommunication::Monitor::stop_monitoring();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        WarmResetNotificationTest::TearDown();
    }
};

INSTANTIATE_TEST_SUITE_P(
    TimeoutScenarios,
    WarmResetProcessWaitTest,
    ::testing::Values(
        // Case 1: Pre Timeout (101).
        // Wait 1ms for Pre. Don't send signal. Fails immediately.
        TimeoutParams{std::chrono::milliseconds(1), std::chrono::seconds(1), 101, false},

        // Case 2: Post Timeout (102).
        // Wait 2s for Pre (success), 1ms for Post (fail). Send Pre signal only.
        TimeoutParams{std::chrono::seconds(2), std::chrono::milliseconds(1), 102, true}),
    [](const testing::TestParamInfo<TimeoutParams>& info) {
        return info.param.expected_rc == 101 ? "PreTimeout_101" : "PostTimeout_102";
    });

TEST_P(WarmResetProcessWaitTest, ValidatesTimeoutLogic) {
    auto params = GetParam();
    tt::umd::test_utils::MultiProcessPipe pipe(1);

    pid_t pid = fork();

    if (pid == 0) {
        int result = run_child_monitor_logic(
            std::chrono::duration_cast<std::chrono::seconds>(params.pre_wait),
            std::chrono::duration_cast<std::chrono::seconds>(params.post_wait),
            [&]() { pipe.signal_ready_from_child(0); });
        _exit(result);
    }

    ASSERT_TRUE(pipe.wait_for_all_children(5));

    if (params.should_trigger_pre) {
        // SAFETY CHECK: Ensure the background thread actually created the socket.
        // This is much better than a hardcoded sleep.
        std::string socket_path =
            std::string(WarmResetCommunication::LISTENER_DIR) + "/client_" + std::to_string(pid) + ".sock";

        // Quick spin-wait (usually exits instantly).
        while (!std::filesystem::exists(socket_path)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        // Now we are 100% sure the listener is active.
        WarmResetCommunication::Notifier::notify_all_listeners_pre_reset(std::chrono::milliseconds(500));
    }

    int status;
    waitpid(pid, &status, 0);

    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), params.expected_rc);
}

// A non-empty warm reset request in which no entry names a device must reset nothing: it returns false, and a
// monitoring process is never told a reset is coming. The notification check is what tells a refused request apart
// from a reset that was attempted and failed.
class WarmResetUnmatchedRequestTest : public WarmResetNotificationTest {
protected:
    struct Outcome {
        bool request_result;
        int monitor_exit_code;
    };

    // Exit code of the monitor process when no pre-reset notification arrived within its wait.
    static constexpr int NO_PRE_RESET_NOTIFICATION = 101;

    // The request is synchronous and a reset notifies listeners before it starts, so this short window is enough to
    // see a notification; a refused request leaves the monitor idle for all of it.
    static constexpr std::chrono::seconds PRE_RESET_NOTIFICATION_WAIT{2};

    // Calls request while a monitor process listens for warm reset notifications.
    Outcome request_with_monitor(const std::function<bool()>& request) {
        tt::umd::test_utils::MultiProcessPipe pipe(1);

        pid_t pid = fork();
        if (pid == 0) {
            _exit(run_child_monitor_logic(
                PRE_RESET_NOTIFICATION_WAIT, std::chrono::seconds(1), [&]() { pipe.signal_ready_from_child(0); }));
        }
        if (pid < 0) {
            ADD_FAILURE() << "fork() failed";
            return {true, -1};
        }

        EXPECT_TRUE(pipe.wait_for_all_children(5));
        wait_for_socket_state(pid, true);

        const bool request_result = request();

        int status = 0;
        waitpid(pid, &status, 0);
        EXPECT_TRUE(WIFEXITED(status));
        return {request_result, WEXITSTATUS(status)};
    }
};

struct UnmatchedChipIds {
    std::string name;
    std::vector<int> chip_ids;
};

class WarmResetUnmatchedChipIdTest : public WarmResetUnmatchedRequestTest,
                                     public testing::WithParamInterface<UnmatchedChipIds> {};

INSTANTIATE_TEST_SUITE_P(
    UnmatchedChipIds,
    WarmResetUnmatchedChipIdTest,
    testing::Values(
        UnmatchedChipIds{"Negative", {-1}},
        UnmatchedChipIds{"OutOfRange", {1000}},
        UnmatchedChipIds{"NegativeAndOutOfRange", {-1, 1000}}),
    [](const testing::TestParamInfo<UnmatchedChipIds>& info) { return info.param.name; });

TEST_P(WarmResetUnmatchedChipIdTest, ReturnsFalseWithoutResetting) {
    const std::vector<int> chip_ids = GetParam().chip_ids;

    const Outcome outcome = request_with_monitor([&]() { return WarmReset::warm_reset_chip_id(chip_ids); });

    EXPECT_FALSE(outcome.request_result);
    EXPECT_EQ(outcome.monitor_exit_code, NO_PRE_RESET_NOTIFICATION);
}

TEST_F(WarmResetUnmatchedRequestTest, PciBdfsReturnFalseWithoutResetting) {
    const Outcome outcome = request_with_monitor([]() { return WarmReset::warm_reset_pci_bdfs({"0000:ff:1f.7"}); });

    EXPECT_FALSE(outcome.request_result);
    EXPECT_EQ(outcome.monitor_exit_code, NO_PRE_RESET_NOTIFICATION);
}

TEST_F(WarmResetUnmatchedRequestTest, WithRecoveryChipIdsReturnFalseWithoutResetting) {
    const Outcome outcome = request_with_monitor([]() { return WarmResetWithRecovery::warm_reset_chip_id({-1}, 1); });

    EXPECT_FALSE(outcome.request_result);
    EXPECT_EQ(outcome.monitor_exit_code, NO_PRE_RESET_NOTIFICATION);
}

TEST_F(WarmResetUnmatchedRequestTest, WithRecoveryPciBdfsReturnFalseWithoutResetting) {
    const Outcome outcome =
        request_with_monitor([]() { return WarmResetWithRecovery::warm_reset_pci_bdfs({"0000:ff:1f.7"}, 1); });

    EXPECT_FALSE(outcome.request_result);
    EXPECT_EQ(outcome.monitor_exit_code, NO_PRE_RESET_NOTIFICATION);
}

// After a warm reset, P2 must tear down and recreate its Cluster while P1 still holds pre-reset FDs.
TEST(WarmResetTest, StaleFileDescriptorClusterRecovery) {
    if constexpr (utils::is_arm_platform()) {
        GTEST_SKIP() << "Warm reset is disabled on ARM64 due to instability.";
    }

    if (PCIDevice::enumerate_devices().empty()) {
        GTEST_SKIP() << "No chips present on the system.";
    }

    // KMD versions after 2.8.0 disable PCIe hot-plug on galaxy machines. Without this,
    // a warm reset triggers PCI remove/re-probe, creating new cdevs on the host while
    // Docker's device inodes remain stale. If a process holds pre-reset FDs, the old cdev
    // stays alive via refcount, and chrdev_open() dispatches new opens to it instead of
    // falling through cdev_map to the new cdev — blocking all device access in the container.
    static constexpr SemVer MIN_KMD_VERSION{2, 8, 0};
    if (PCIDevice::read_kmd_version() < MIN_KMD_VERSION) {
        GTEST_SKIP() << "KMD version " << PCIDevice::read_kmd_version().str() << " is below required "
                     << MIN_KMD_VERSION.str();
    }

    static constexpr int NUM_CHILDREN = 2;
    static constexpr int P1_SLOT = 0;
    static constexpr int P2_SLOT = 1;
    static constexpr int RESET_DONE_SLOT = 0;
    static constexpr int SYNC_TIMEOUT_S = 180;

    static constexpr int EXIT_SUCCESS_CODE = 0;
    static constexpr int EXIT_FAILURE_CODE = 1;   // rebuild never produced a usable Cluster
    static constexpr int EXIT_TIMEOUT_CODE = 2;   // never received the reset-done signal
    static constexpr int EXIT_TEARDOWN_CODE = 3;  // destroying the pre-reset Cluster threw

    // Each reset+discovery attempt is empirically ~70s; derive P2's wait from the full retry budget so
    // it never times out mid-reset and misreports the reset as a rebuild failure.
    static constexpr int WARM_RESET_MAX_ATTEMPTS = 3;
    static constexpr int RESET_ATTEMPT_BUDGET_S = 120;
    static constexpr int P2_RESET_WAIT_S = (WARM_RESET_MAX_ATTEMPTS + 1) * RESET_ATTEMPT_BUDGET_S;

    static constexpr int P2_REBUILD_WATCHDOG_S = 300;

    test_utils::MultiProcessEvent children_ready(NUM_CHILDREN);
    test_utils::MultiProcessEvent reset_done(1);

    // P1: holds Cluster (stale FDs) and never releases.
    pid_t p1 = fork();
    ASSERT_NE(p1, -1);
    if (p1 == 0) {
        auto cluster = std::make_unique<Cluster>();
        (void)cluster;
        children_ready.notify(P1_SLOT);
        pause();
        _exit(EXIT_SUCCESS_CODE);
    }

    // P2: holds Cluster, waits for reset, then destroys and recreates.
    pid_t p2 = fork();
    if (p2 == -1) {
        test_utils::terminate_processes({p1});
        FAIL() << "Second fork() failed";
    }
    if (p2 == 0) {
        auto cluster = std::make_unique<Cluster>();
        children_ready.notify(P2_SLOT);

        if (!reset_done.wait_for(RESET_DONE_SLOT, P2_RESET_WAIT_S)) {
            _exit(EXIT_TIMEOUT_CODE);
        }

        // Release this process's stale FDs; the destructor touches just-reset devices, so guard it.
        try {
            cluster.reset();
        } catch (const std::exception& e) {
            std::cerr << "P2 teardown threw: " << e.what() << std::endl;  // endl flushes before _exit
            _exit(EXIT_TEARDOWN_CODE);
        }

        try {
            cluster = std::make_unique<Cluster>();
        } catch (const std::exception& e) {
            std::cerr << "P2 rebuild threw: " << e.what() << std::endl;
            _exit(EXIT_FAILURE_CODE);
        }
        _exit(cluster->get_target_device_ids().empty() ? EXIT_FAILURE_CODE : EXIT_SUCCESS_CODE);
    }

    if (!children_ready.wait_for_all(SYNC_TIMEOUT_S)) {
        test_utils::terminate_processes({p1, p2});
        FAIL() << "Timed out waiting for child processes to create Cluster.";
    }

    // Only signal P2 once the board actually recovered, so a reset failure isn't blamed on the rebuild.
    if (!WarmResetWithRecovery::warm_reset(WARM_RESET_MAX_ATTEMPTS)) {
        test_utils::terminate_processes({p1, p2});
        FAIL() << "Warm reset with recovery failed to bring the board back; P2 rebuild not exercised.";
    }

    reset_done.notify(RESET_DONE_SLOT);

    // Bounded reap so a stuck P2 can't hang the test.
    int status = 0;
    if (!test_utils::wait_for_child(p2, &status, P2_REBUILD_WATCHDOG_S)) {
        test_utils::terminate_processes({p1, p2});
        FAIL() << "P2 did not finish teardown+rebuild within " << P2_REBUILD_WATCHDOG_S << "s; treating as a hang.";
    }

    EXPECT_TRUE(WIFEXITED(status)) << "P2 did not exit normally (killed by signal or crashed).";
    if (WIFEXITED(status)) {
        const int rc = WEXITSTATUS(status);
        EXPECT_EQ(rc, EXIT_SUCCESS_CODE) << "P2 did not recover after warm reset (exit code " << rc << "): "
                                         << (rc == EXIT_TIMEOUT_CODE    ? "never received the reset-done signal"
                                             : rc == EXIT_TEARDOWN_CODE ? "destroying the pre-reset Cluster threw"
                                             : rc == EXIT_FAILURE_CODE
                                                 ? "failed to recreate Cluster while P1 held stale FDs"
                                                 : "unknown failure");
    }

    test_utils::terminate_processes({p1});
}
