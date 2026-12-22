// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// DMA reads through TTDevice::create_dma_queue(), which on Blackhole runs them on the DRISC data mover program of
// DRAM bank 0 and sleeps on the driver's counter wait until the program raises an MSI.

#include <fcntl.h>
#include <fmt/ranges.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "drisc_fixture.hpp"
#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/tt_device/dma_queue.hpp"
#include "tt-umd/types/blackhole_arc.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/warm_reset.hpp"
#include "tt_device/protocol/pcie_dma/drisc_dma_queue.hpp"

using namespace tt::umd;
using namespace tt::umd::drisc_test;
using namespace std::chrono_literals;

namespace {

constexpr uint32_t SEED = 0x47;
constexpr uint8_t UNTOUCHED = 0xCD;
constexpr uint64_t TAG = 7;
constexpr uint64_t SRC = 0x4000'0000;

// Whether the driver has the counter wait, which came with the query of the MSI target.
bool driver_has_counter_wait(int pci_device_id) {
    const std::string path = "/dev/tenstorrent/" + std::to_string(pci_device_id);
    tt_device_t* kmd = nullptr;
    if (tt_device_open(path.c_str(), &kmd, 0) != 0) {
        return false;
    }
    uint64_t address = 0;
    uint32_t data = 0;
    const bool has_counter_wait = tt_device_get_msi_target(kmd, 0, &address, &data) == 0;
    tt_device_close(kmd);
    return has_counter_wait;
}

using QueueError = error::UmdException<error::RuntimeError>;

// Tests that disturb more than the DRISC: they reset the card or let IOMMU faults happen. They run only when this is
// set to 1.
constexpr const char* ENV_DISRUPTIVE = "TT_UMD_DRISC_DISRUPTIVE";
// Set in a child process: the write end of the pipe on which it tells its parent it is ready.
constexpr const char* ENV_CHILD_FD = "TT_UMD_DRISC_CHILD_FD";

// A copy of this test program that runs one test, the child half of a test that needs two processes.
class ChildProcess {
public:
    explicit ChildProcess(const std::string& test) {
        int fds[2] = {-1, -1};
        if (pipe(fds) != 0 || fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0) {
            throw std::runtime_error("Creating the child's pipe failed.");
        }
        ready_fd_ = fds[0];
        std::vector<std::string> env_strings;
        for (char** e = environ; *e != nullptr; e++) {
            env_strings.emplace_back(*e);
        }
        env_strings.push_back(std::string(ENV_CHILD_FD) + "=" + std::to_string(fds[1]));
        std::vector<char*> envp;
        envp.reserve(env_strings.size() + 1);
        for (std::string& e : env_strings) {
            envp.push_back(e.data());
        }
        envp.push_back(nullptr);
        std::string exe = "/proc/self/exe";
        std::string filter = "--gtest_filter=" + test;
        std::vector<char*> argv = {exe.data(), filter.data(), nullptr};
        const int result = posix_spawn(&pid_, exe.c_str(), nullptr, nullptr, argv.data(), envp.data());
        close(fds[1]);
        if (result != 0) {
            pid_ = -1;
            throw std::runtime_error("Starting the child failed: " + std::string(strerror(result)) + ".");
        }
    }

    ~ChildProcess() {
        if (pid_ > 0) {
            kill_and_reap();
        }
        close(ready_fd_);
    }

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;
    ChildProcess(ChildProcess&&) = delete;
    ChildProcess& operator=(ChildProcess&&) = delete;

    bool wait_ready(std::chrono::milliseconds timeout) const {
        pollfd ready{ready_fd_, POLLIN, 0};
        char byte = 0;
        return poll(&ready, 1, static_cast<int>(timeout.count())) == 1 && read(ready_fd_, &byte, 1) == 1;
    }

    void kill_and_reap() {
        kill(pid_, SIGKILL);
        waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }

    // The child's exit status, once it has exited.
    int wait_exit() {
        int status = 0;
        waitpid(pid_, &status, 0);
        pid_ = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

private:
    pid_t pid_ = -1;
    int ready_fd_ = -1;
};

bool is_child() { return std::getenv(ENV_CHILD_FD) != nullptr; }

// In a child: tells the parent it is ready.
void tell_parent_ready() {
    const int fd = std::stoi(std::getenv(ENV_CHILD_FD));
    const char byte = 'r';
    if (write(fd, &byte, 1) != 1) {
        throw std::runtime_error("Telling the parent failed.");
    }
}

}  // namespace

// A DMA queue on the first card. Skips unless TT_UMD_DRISC_ELF names the program, the card is a Blackhole, the IOMMU
// is on and the driver has the counter wait.
class DriscDmaQueueTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (std::getenv(ENV_ELF) == nullptr) {
            GTEST_SKIP() << "Set " << ENV_ELF << " to the DRISC data mover program's ELF.";
        }
        const std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No PCIe-attached Tenstorrent device.";
        }
        if (!PCIDevice(pci_device_ids.at(0)).is_iommu_enabled()) {
            GTEST_SKIP() << "The IOMMU is off.";
        }
        if (!driver_has_counter_wait(pci_device_ids.at(0))) {
            GTEST_SKIP() << "The kernel driver has no counter wait.";
        }
        tt_device_ = create_tt_device(pci_device_ids.at(0));
        if (tt_device_->get_arch() != tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "DRISCs exist only on Blackhole.";
        }
        tt_device_->set_power_state(PowerState::HIGH);
        tt_device_->init_tt_device();
        tt_device_->set_clock_state(ClockState::BUSY);
        queue_ = tt_device_->create_dma_queue();
    }

    void TearDown() override {
        if (tt_device_ == nullptr) {
            return;
        }
        // The program writes to the host buffers until the queue is gone.
        queue_.reset();
        host_buffers_.clear();
        if (device_reset_) {
            // A reset took the device's windows away, so any access through them would fault. Leak the device.
            [[maybe_unused]] TTDevice* leaked = tt_device_.release();
            return;
        }
        tt_device_->set_clock_state(ClockState::IDLE);
        tt_device_->set_power_state(PowerState::LOW);
    }

    // Replaces the queue with one whose waits spin this long before sleeping.
    void use_spin_time(std::chrono::nanoseconds spin) {
        queue_.reset();
        queue_ = std::make_unique<DriscDmaQueue>(tt_device_.get(), std::getenv(ENV_ELF), spin);
    }

    // Host memory pinned for the device, reached by its IOVA, filled with UNTOUCHED.
    uint8_t* host_buffer(size_t size, uint64_t* iova) {
        host_buffers_.push_back(tt_device_->get_system_memory_allocator()->allocate_buffer(size));
        *iova = host_buffers_.back()->get_iova();
        auto* data = static_cast<uint8_t*>(host_buffers_.back()->get_va());
        std::memset(data, UNTOUCHED, size);
        return data;
    }

    void fill_bank0(uint64_t addr, size_t size) {
        std::vector<uint32_t> words(size / sizeof(uint32_t));
        fill_pattern(words.data(), size, SEED, addr);
        tt_device_->write_to_device(words.data(), BANK0_ENDPOINT, addr, size);
    }

    // Waits for each submitted batch in turn, as a caller would.
    std::vector<DmaCompletion> wait_all(size_t batches) {
        std::vector<DmaCompletion> all;
        while (all.size() < batches) {
            const std::vector<DmaCompletion> completions = queue_->wait(5s);
            if (completions.empty()) {
                break;
            }
            all.insert(all.end(), completions.begin(), completions.end());
        }
        return all;
    }

    std::unique_ptr<TTDevice> tt_device_;
    std::unique_ptr<DmaQueue> queue_;
    // Set once the test has reset the device: teardown then leaves it alone.
    bool device_reset_ = false;

private:
    std::vector<std::unique_ptr<SysmemBuffer>> host_buffers_;
};

class DriscDmaQueueReadTest : public DriscDmaQueueTest, public ::testing::WithParamInterface<size_t> {};

// One read puts every byte in host memory, and nothing past its end. 256 MiB takes long enough for wait() to sleep.
TEST_P(DriscDmaQueueReadTest, LandsInHostMemory) {
    const size_t size = GetParam();
    fill_bank0(SRC, size);
    uint64_t iova = 0;
    const uint8_t* data = host_buffer(size + 64, &iova);

    queue_->submit(std::vector<DmaRead>{{iova, SRC, size, BANK0_ENDPOINT}}, TAG);
    const std::vector<DmaCompletion> completions = queue_->wait(5s);

    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].tag, TAG);
    EXPECT_EQ(completions[0].error, 0);
    EXPECT_EQ(find_pattern_mismatch(data, size, SEED, SRC), NO_MISMATCH);
    EXPECT_EQ(data[size], UNTOUCHED);
}

INSTANTIATE_TEST_SUITE_P(
    Drisc,
    DriscDmaQueueReadTest,
    ::testing::Values(64, 16 * 1024, 1024 * 1024, 256 * 1024 * 1024),
    [](const auto& info) { return std::to_string(info.param); });

// More batches than the program's command ring holds, two reads each: submit() waits for room, and the batches
// complete in order with their data in place.
TEST_F(DriscDmaQueueTest, BatchesCompleteInOrder) {
    constexpr size_t BATCHES = 100;
    constexpr size_t READ_SIZE = 512 * 1024;
    constexpr size_t BATCH_SIZE = 2 * READ_SIZE;
    fill_bank0(SRC, BATCHES * BATCH_SIZE);
    uint64_t iova = 0;
    const uint8_t* data = host_buffer(BATCHES * BATCH_SIZE, &iova);

    for (uint64_t batch = 0; batch < BATCHES; batch++) {
        const uint64_t offset = batch * BATCH_SIZE;
        queue_->submit(
            std::vector<DmaRead>{
                {iova + offset, SRC + offset, READ_SIZE, BANK0_ENDPOINT},
                {iova + offset + READ_SIZE, SRC + offset + READ_SIZE, READ_SIZE, BANK0_ENDPOINT}},
            batch);
    }
    const std::vector<DmaCompletion> completions = wait_all(BATCHES);

    ASSERT_EQ(completions.size(), BATCHES);
    for (uint64_t batch = 0; batch < BATCHES; batch++) {
        EXPECT_EQ(completions[batch].tag, batch);
        EXPECT_EQ(completions[batch].error, 0);
    }
    EXPECT_EQ(find_pattern_mismatch(data, BATCHES * BATCH_SIZE, SEED, SRC), NO_MISMATCH);
}

// A wait() that sleeps until the read is done takes exactly one interrupt: the program's MSI.
TEST_F(DriscDmaQueueTest, SleepingWaitTakesOneInterrupt) {
    constexpr size_t SIZE = 256 * 1024 * 1024;
    uint64_t iova = 0;
    host_buffer(SIZE, &iova);
    const int64_t before = interrupt_count();
    ASSERT_GE(before, 0) << "The KMD registered no interrupt.";

    queue_->submit(std::vector<DmaRead>{{iova, SRC, SIZE, BANK0_ENDPOINT}}, TAG);
    ASSERT_EQ(queue_->wait(5s).size(), 1u);
    std::this_thread::sleep_for(20ms);

    EXPECT_EQ(interrupt_count(), before + 1);
}

// A wait() with no time to wait returns nothing while the read is still running; a later one returns it.
TEST_F(DriscDmaQueueTest, ZeroTimeoutCollectsOnlyFinishedBatches) {
    constexpr size_t SIZE = 256 * 1024 * 1024;
    uint64_t iova = 0;
    host_buffer(SIZE, &iova);

    queue_->submit(std::vector<DmaRead>{{iova, SRC, SIZE, BANK0_ENDPOINT}}, TAG);

    EXPECT_TRUE(queue_->wait(0ms).empty());
    EXPECT_EQ(queue_->wait(5s).size(), 1u);
}

TEST_F(DriscDmaQueueTest, WritesAreRefused) {
    EXPECT_THROW(queue_->submit(std::vector<DmaWrite>{{0x1000, SRC, 64, BANK0_ENDPOINT}}, TAG), QueueError);
}

// The DRISC runs one program, so a device has one queue at a time.
TEST_F(DriscDmaQueueTest, SecondQueueIsRefused) {
    EXPECT_THROW(static_cast<void>(tt_device_->create_dma_queue()), QueueError);
}

// Many reads back to back with waits that always sleep: each time submit() finds the ring full it arms a ticket and
// sleeps, so interrupts come in a burst, and some merge. Every batch still completes, in order, with its data.
TEST_F(DriscDmaQueueTest, SleepingWaitsInABurst) {
    constexpr size_t BATCHES = 1000;
    constexpr size_t READ_SIZE = 64 * 1024;
    use_spin_time(std::chrono::nanoseconds(0));
    fill_bank0(SRC, BATCHES * READ_SIZE);
    uint64_t iova = 0;
    const uint8_t* data = host_buffer(BATCHES * READ_SIZE, &iova);
    const int64_t interrupts_before = interrupt_count();

    for (uint64_t batch = 0; batch < BATCHES; batch++) {
        const uint64_t offset = batch * READ_SIZE;
        queue_->submit(std::vector<DmaRead>{{iova + offset, SRC + offset, READ_SIZE, BANK0_ENDPOINT}}, batch);
    }
    const std::vector<DmaCompletion> completions = wait_all(BATCHES);

    ASSERT_EQ(completions.size(), BATCHES);
    for (uint64_t batch = 0; batch < BATCHES; batch++) {
        EXPECT_EQ(completions[batch].tag, batch);
        EXPECT_EQ(completions[batch].error, 0);
    }
    EXPECT_EQ(find_pattern_mismatch(data, BATCHES * READ_SIZE, SEED, SRC), NO_MISMATCH);
    EXPECT_GT(interrupt_count(), interrupts_before) << "No wait slept.";
}

// Stray MSIs on the same vector while a wait sleeps, from the firmware (ARC's SEND_PCIE_MSI, every millisecond): the
// driver rechecks the counter on each, and the wait still ends only with the read.
TEST_F(DriscDmaQueueTest, StrayMsisDoNotEndAWaitEarly) {
    constexpr size_t SIZE = size_t{1} << 30;
    constexpr size_t TAIL = 64 * 1024;
    use_spin_time(std::chrono::nanoseconds(0));
    fill_bank0(SRC + SIZE - TAIL, TAIL);
    uint64_t iova = 0;
    const uint8_t* data = host_buffer(SIZE, &iova);
    std::atomic<bool> stop{false};
    std::atomic<int> stray_msis{0};
    std::thread stray([&] {
        std::unique_ptr<TTDevice> arc = create_tt_device(PCIDevice::enumerate_devices().at(0));
        arc->init_tt_device();
        while (!stop) {
            arc->send_device_command(static_cast<uint32_t>(blackhole::ArcMessageType::SEND_PCIE_MSI), {0});
            stray_msis++;
            std::this_thread::sleep_for(1ms);
        }
    });
    while (stray_msis == 0) {
        std::this_thread::sleep_for(1ms);
    }

    const int stray_before = stray_msis;
    queue_->submit(std::vector<DmaRead>{{iova, SRC, SIZE, BANK0_ENDPOINT}}, TAG);
    const std::vector<DmaCompletion> completions = queue_->wait(5s);
    const int stray_during = stray_msis - stray_before;
    stop = true;
    stray.join();

    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].error, 0);
    EXPECT_EQ(find_pattern_mismatch(data + SIZE - TAIL, TAIL, SEED, SRC + SIZE - TAIL), NO_MISMATCH);
    EXPECT_GT(stray_during, 0) << "No stray MSI was sent during the wait.";
}

// Tests that need two processes. The child halves skip unless started by their parent.
class DriscDmaQueueChild : public DriscDmaQueueTest {
protected:
    void SetUp() override {
        if (!is_child()) {
            GTEST_SKIP() << "Runs only as the child of a DriscDmaQueueDisruptiveTest.";
        }
        DriscDmaQueueTest::SetUp();
    }
};

// Child of OwnerKilledMidRead: queues 8 GiB of reads, about 150 ms of work, then waits until it is killed.
TEST_F(DriscDmaQueueChild, ReadsUntilKilled) {
    constexpr size_t SIZE = size_t{1} << 30;
    uint64_t iova = 0;
    host_buffer(SIZE, &iova);
    for (uint64_t batch = 0; batch < 8; batch++) {
        queue_->submit(std::vector<DmaRead>{{iova, 0, SIZE, BANK0_ENDPOINT}}, batch);
    }
    tell_parent_ready();
    while (true) {
        queue_->wait(10s);
    }
}

// Child of ResetWhileSleeping: resets the card.
TEST(DriscDmaQueueResetChild, ResetsDevice) {
    if (!is_child()) {
        GTEST_SKIP() << "Runs only as the child of DriscDmaQueueDisruptiveTest.ResetWhileSleeping.";
    }
    tell_parent_ready();
    EXPECT_TRUE(WarmReset::warm_reset_chip_id({0}));
}

class DriscDmaQueueDisruptiveTest : public DriscDmaQueueTest {
protected:
    void SetUp() override {
        const char* disruptive = std::getenv(ENV_DISRUPTIVE);
        if (disruptive == nullptr || std::string(disruptive) != "1" || is_child()) {
            GTEST_SKIP() << "Set " << ENV_DISRUPTIVE << "=1 to reset the card and allow IOMMU faults.";
        }
        DriscDmaQueueTest::SetUp();
    }

    // Commands the DRISC program has finished, from its control block in L1, whoever runs it.
    uint32_t program_commands_done() {
        constexpr uint64_t L1_NOC_BASE = 0x20'0000'0000;  // DRISC L1 as the NOC sees it.
        const CoreCoord drisc(0, 0, tt::CoreType::DRAM, tt::CoordSystem::NOC0);
        uint32_t done = 0;
        tt_device_->read_from_device(
            &done, drisc, L1_NOC_BASE + mover::CTRL_BASE + offsetof(mover::Ctrl, cmds_done), sizeof(done), NocId::NOC1);
        return done;
    }
};

// A process killed mid-read: closing its file descriptors releases the DRISC lock and unpins its buffers, but nothing
// stops the program, which keeps working through the dead process's commands into IOVAs that are no longer mapped.
// Logs how long it goes on, then checks that a new queue takes the DRISC over and reads correctly.
TEST_F(DriscDmaQueueDisruptiveTest, OwnerKilledMidRead) {
    constexpr uint32_t CHILD_COMMANDS = 8;
    queue_.reset();
    ChildProcess child("DriscDmaQueueChild.ReadsUntilKilled");
    ASSERT_TRUE(child.wait_ready(60s)) << "The child did not start reading.";
    std::this_thread::sleep_for(20ms);

    const auto killed = std::chrono::steady_clock::now();
    child.kill_and_reap();
    const std::chrono::duration<double, std::milli> exit_time = std::chrono::steady_clock::now() - killed;
    std::vector<std::string> timeline;
    uint32_t done = program_commands_done();
    timeline.push_back(fmt::format("{} at {:.0f} ms", done, exit_time.count()));
    auto last_change = std::chrono::steady_clock::now();
    while (done < CHILD_COMMANDS && std::chrono::steady_clock::now() - last_change < 500ms) {
        std::this_thread::sleep_for(5ms);
        const uint32_t now_done = program_commands_done();
        if (now_done != done) {
            done = now_done;
            last_change = std::chrono::steady_clock::now();
            const std::chrono::duration<double, std::milli> since_kill = last_change - killed;
            timeline.push_back(fmt::format("{} at {:.0f} ms", done, since_kill.count()));
        }
    }
    log_info(
        tt::LogUMD,
        "Killed owner exited after {:.1f} ms. Commands its orphaned program finished (of {}), from the kill: {}.",
        exit_time.count(),
        CHILD_COMMANDS,
        fmt::join(timeline, ", "));

    queue_ = tt_device_->create_dma_queue();
    constexpr size_t SIZE = 1024 * 1024;
    fill_bank0(SRC, SIZE);
    uint64_t iova = 0;
    const uint8_t* data = host_buffer(SIZE, &iova);
    queue_->submit(std::vector<DmaRead>{{iova, SRC, SIZE, BANK0_ENDPOINT}}, TAG);
    const std::vector<DmaCompletion> completions = queue_->wait(5s);

    EXPECT_LT(exit_time, std::chrono::seconds(11)) << "The killed owner's exit waited out more than a counter wait.";
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].error, 0);
    EXPECT_EQ(find_pattern_mismatch(data, SIZE, SEED, SRC), NO_MISMATCH);
}

// A device reset while a wait sleeps: the driver fails the wait, the queue reports the reset and refuses any further
// use, and tearing it down leaves the device alone.
TEST_F(DriscDmaQueueDisruptiveTest, ResetWhileSleeping) {
    constexpr size_t SIZE = size_t{1} << 30;
    use_spin_time(std::chrono::nanoseconds(0));
    uint64_t iova = 0;
    host_buffer(SIZE, &iova);
    ChildProcess resetter("DriscDmaQueueResetChild.ResetsDevice");
    ASSERT_TRUE(resetter.wait_ready(60s)) << "The resetting child did not start.";
    device_reset_ = true;

    // Reads back to back, 19 ms each, so that a wait is asleep when the reset comes.
    std::string error;
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    try {
        for (uint64_t batch = 0; std::chrono::steady_clock::now() < deadline; batch++) {
            queue_->submit(std::vector<DmaRead>{{iova, 0, SIZE, BANK0_ENDPOINT}}, batch);
            queue_->wait(5s);
        }
    } catch (const QueueError& e) {
        error = e.what();
    }

    EXPECT_NE(error.find("reset"), std::string::npos) << "No reset reported; error: " << error;
    EXPECT_THROW(queue_->wait(0ms), QueueError);
    EXPECT_EQ(resetter.wait_exit(), 0) << "The reset failed.";
}

struct RejectedBatch {
    std::string name;
    std::vector<DmaRead> reads;
};

class DriscDmaQueueRejectTest : public DriscDmaQueueTest, public ::testing::WithParamInterface<RejectedBatch> {};

// A batch the program can't run is refused before any of it is queued.
TEST_P(DriscDmaQueueRejectTest, SubmitThrows) { EXPECT_THROW(queue_->submit(GetParam().reads, TAG), QueueError); }

INSTANTIATE_TEST_SUITE_P(
    Drisc,
    DriscDmaQueueRejectTest,
    ::testing::Values(
        RejectedBatch{"Empty", {}},
        RejectedBatch{"OtherBank", {{0x1000, SRC, 64, CoreCoord(0, 2, tt::CoreType::DRAM, tt::CoordSystem::NOC0)}}},
        RejectedBatch{"TensixCore", {{0x1000, SRC, 64, CoreCoord(1, 2, tt::CoreType::TENSIX, tt::CoordSystem::NOC0)}}},
        RejectedBatch{"ZeroSize", {{0x1000, SRC, 0, BANK0_ENDPOINT}}},
        RejectedBatch{"UnalignedSize", {{0x1000, SRC, 100, BANK0_ENDPOINT}}},
        RejectedBatch{"UnalignedSource", {{0x1000, SRC + 32, 64, BANK0_ENDPOINT}}},
        RejectedBatch{"UnalignedDestination", {{0x1020, SRC, 64, BANK0_ENDPOINT}}},
        RejectedBatch{"PastEndOfBank", {{0x1000, 0xFF00'0000 - 64, 128, BANK0_ENDPOINT}}},
        RejectedBatch{"UnreachableDestination", {{1ULL << 62, SRC, 64, BANK0_ENDPOINT}}}),
    [](const auto& info) { return info.param.name; });

// Benchmarks: latency, CPU time and bandwidth of reads at several spin times, from always sleeping to never sleeping.
// They run only when TT_UMD_DRISC_BENCH_DIR names a folder for their CSV files.
//
// The host buffer's pages matter: device writes into 4 KiB pages miss in the IOMMU and top out near 44 GB/s, while a
// 1 GiB buffer, which UMD backs with a 1 GiB hugepage when the host has one, takes the link's full rate. So latency is
// measured on both.
namespace {

constexpr const char* ENV_BENCH_DIR = "TT_UMD_DRISC_BENCH_DIR";
// How long a wait spins before it sleeps, in microseconds; -1 never sleeps.
const std::vector<int64_t> SPIN_US = {0, 10, 13, 25, 50, 100, -1};
// Spin times of the bandwidth sweep: always sleep, the default, never sleep.
const std::vector<int64_t> SWEEP_SPIN_US = {0, 13, -1};
constexpr size_t KIB = 1024;
constexpr size_t MIB = 1024 * KIB;
constexpr size_t GIB = 1024 * MIB;
const std::vector<size_t> LATENCY_SIZES = {
    1 * KIB,
    4 * KIB,
    16 * KIB,
    64 * KIB,
    256 * KIB,
    1 * MIB,
    4 * MIB,
    16 * MIB,
    64 * MIB,
    128 * MIB,
    256 * MIB,
    1 * GIB};
const std::vector<size_t> BANDWIDTH_SIZES = {
    4 * KIB, 16 * KIB, 64 * KIB, 256 * KIB, 1 * MIB, 4 * MIB, 16 * MIB, 64 * MIB, 128 * MIB, 256 * MIB, 1 * GIB};
// Reads per latency point: 2000, or fewer for large reads so that a point moves at most 16 GiB.
constexpr size_t MAX_TIMED_READS = 2000;
constexpr size_t MIN_TIMED_READS = 16;
constexpr size_t BYTES_PER_POINT = 16 * GIB;
constexpr int BANDWIDTH_RUNS = 3;

size_t timed_reads(size_t size) { return std::clamp(BYTES_PER_POINT / size, MIN_TIMED_READS, MAX_TIMED_READS); }

std::chrono::nanoseconds spin_time(int64_t spin_us) {
    return spin_us < 0 ? std::chrono::nanoseconds::max() : std::chrono::microseconds(spin_us);
}

// CPU time of the calling thread, user and kernel: what waiting costs the waiter.
double thread_cpu_seconds() {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<double>(now.tv_sec) + static_cast<double>(now.tv_nsec) * 1e-9;
}

// Nearest-rank percentile of sorted samples.
double percentile(const std::vector<double>& sorted, double fraction) {
    const auto rank = static_cast<size_t>(std::ceil(fraction * static_cast<double>(sorted.size())));
    return sorted.at(std::max<size_t>(rank, 1) - 1);
}

}  // namespace

class DriscDmaQueueBench : public DriscDmaQueueTest {
protected:
    void SetUp() override {
        const char* dir = std::getenv(ENV_BENCH_DIR);
        if (dir == nullptr) {
            GTEST_SKIP() << "Set " << ENV_BENCH_DIR << " to a folder for the benchmark's CSV files.";
        }
        dir_ = dir;
        DriscDmaQueueTest::SetUp();
    }

    void use_spin_us(int64_t spin_us) { use_spin_time(spin_time(spin_us)); }

    // Waits until `batches` batches have completed without error.
    void wait_for(size_t batches) {
        size_t completed = 0;
        while (completed < batches) {
            const std::vector<DmaCompletion> completions = queue_->wait(5s);
            if (completions.empty()) {
                throw std::runtime_error("A read did not complete within 5 s.");
            }
            for (const DmaCompletion& completion : completions) {
                if (completion.error != 0) {
                    throw std::runtime_error("A read failed with error " + std::to_string(completion.error) + ".");
                }
            }
            completed += completions.size();
        }
    }

    void read(uint64_t iova, uint64_t src, size_t size) {
        queue_->submit(std::vector<DmaRead>{{iova, src, size, BANK0_ENDPOINT}}, TAG);
        wait_for(1);
    }

    // One read at a time, from submit() to wait() returning it, for each spin time and each size up to max_size, into
    // a buffer of buffer_size. Writes every sample to <name>.csv and the percentiles, CPU time and interrupts per read
    // to <name>_summary.csv.
    void measure_latency(size_t buffer_size, size_t max_size, const std::string& name) {
        uint64_t iova = 0;
        host_buffer(buffer_size, &iova);
        std::ofstream samples(dir_ + "/" + name + ".csv");
        std::ofstream summary(dir_ + "/" + name + "_summary.csv");
        samples << "spin_us,size,latency_ns\n";
        summary << "spin_us,size,reads,p50_us,p90_us,p99_us,mean_us,max_us,cpu_us_per_read,interrupts_per_read\n";

        for (const int64_t spin_us : SPIN_US) {
            use_spin_us(spin_us);
            for (const size_t size : LATENCY_SIZES) {
                if (size > max_size) {
                    continue;
                }
                const size_t reads = timed_reads(size);
                for (size_t i = 0; i < std::min<size_t>(reads, 50); i++) {
                    read(iova, 0, size);
                }
                std::vector<int64_t> latency_ns;
                latency_ns.reserve(reads);
                const int64_t interrupts_before = interrupt_count();
                const double cpu_before = thread_cpu_seconds();
                for (size_t i = 0; i < reads; i++) {
                    const auto start = std::chrono::steady_clock::now();
                    read(iova, 0, size);
                    latency_ns.push_back(std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count());
                }
                const double cpu_us = (thread_cpu_seconds() - cpu_before) * 1e6;
                const auto interrupts = static_cast<double>(interrupt_count() - interrupts_before);

                std::vector<double> latency_us;
                latency_us.reserve(latency_ns.size());
                double sum_us = 0;
                for (const int64_t ns : latency_ns) {
                    samples << spin_us << "," << size << "," << ns << "\n";
                    latency_us.push_back(static_cast<double>(ns) / 1e3);
                    sum_us += latency_us.back();
                }
                std::sort(latency_us.begin(), latency_us.end());
                const auto count = static_cast<double>(reads);
                summary << spin_us << "," << size << "," << reads << "," << percentile(latency_us, 0.5) << ","
                        << percentile(latency_us, 0.9) << "," << percentile(latency_us, 0.99) << "," << sum_us / count
                        << "," << latency_us.back() << "," << cpu_us / count << "," << interrupts / count << "\n";
                log_info(
                    tt::LogUMD,
                    "{}: spin {} us, {} B: p50 {:.1f} us, p99 {:.1f} us, CPU {:.1f} us and {:.2f} interrupts per read.",
                    name,
                    spin_us,
                    size,
                    percentile(latency_us, 0.5),
                    percentile(latency_us, 0.99),
                    cpu_us / count,
                    interrupts / count);
            }
        }
    }

    std::string dir_;
};

// Into 4 KiB pages: a buffer just over 256 MiB, off any 2 MiB multiple so that it gets no hugepage either.
TEST_F(DriscDmaQueueBench, Latency) { measure_latency(256 * MIB + 4 * KIB, 256 * MIB, "latency"); }

// Into a 1 GiB buffer, on a 1 GiB hugepage if the host has one free.
TEST_F(DriscDmaQueueBench, LatencyOnHugepage) { measure_latency(1 * GIB, 1 * GIB, "latency_hugepage"); }

// Reads of one size submitted back to back, each its own batch, then all waited for, into a 1 GiB buffer. Writes the
// bandwidth, CPU time of the thread and interrupts to bandwidth.csv.
TEST_F(DriscDmaQueueBench, Bandwidth) {
    uint64_t iova = 0;
    host_buffer(1 * GIB, &iova);
    std::ofstream csv(dir_ + "/bandwidth.csv");
    csv << "spin_us,size,reads,run,bytes,wall_s,gb_per_s,thread_cpu_s,cpu_percent,interrupts\n";

    for (const int64_t spin_us : SWEEP_SPIN_US) {
        use_spin_us(spin_us);
        for (const size_t size : BANDWIDTH_SIZES) {
            const size_t reads = std::clamp<size_t>(GIB / size, 4, 16384);
            for (int run = 0; run < BANDWIDTH_RUNS; run++) {
                const int64_t interrupts_before = interrupt_count();
                const double cpu_before = thread_cpu_seconds();
                const auto start = std::chrono::steady_clock::now();
                for (size_t i = 0; i < reads; i++) {
                    const uint64_t offset = (i * size) % GIB;
                    queue_->submit(std::vector<DmaRead>{{iova + offset, offset, size, BANK0_ENDPOINT}}, i);
                }
                wait_for(reads);
                const std::chrono::duration<double> wall = std::chrono::steady_clock::now() - start;
                const double cpu = thread_cpu_seconds() - cpu_before;
                const int64_t interrupts = interrupt_count() - interrupts_before;
                const double bytes = static_cast<double>(reads * size);
                csv << spin_us << "," << size << "," << reads << "," << run << "," << reads * size << ","
                    << wall.count() << "," << bytes / wall.count() / 1e9 << "," << cpu << ","
                    << 100 * cpu / wall.count() << "," << interrupts << "\n";
                log_info(
                    tt::LogUMD,
                    "bandwidth: spin {} us, {} x {} B: {:.1f} GB/s, CPU {:.0f} %, {} interrupts.",
                    spin_us,
                    reads,
                    size,
                    bytes / wall.count() / 1e9,
                    100 * cpu / wall.count(),
                    interrupts);
            }
        }
    }
}

// 1 GiB, as one read and as 256 batches of 4 MiB submitted back to back (submit() waits for room in the program's
// ring), for each spin time. Writes the bandwidth and the CPU time of the thread to long.csv.
TEST_F(DriscDmaQueueBench, LongTransfers) {
    constexpr size_t TOTAL = size_t{1} << 30;
    constexpr size_t BATCH = size_t{4} << 20;
    constexpr size_t BATCHES = TOTAL / BATCH;
    constexpr int RUNS = 5;
    uint64_t iova = 0;
    host_buffer(TOTAL, &iova);
    std::ofstream csv(dir_ + "/long.csv");
    csv << "pattern,spin_us,run,bytes,wall_s,gb_per_s,thread_cpu_s,cpu_percent,interrupts\n";

    for (const int64_t spin_us : SPIN_US) {
        use_spin_us(spin_us);
        for (const std::string_view pattern : {"one_read", "batches_4MiB"}) {
            for (int run = 0; run < RUNS; run++) {
                const int64_t interrupts_before = interrupt_count();
                const double cpu_before = thread_cpu_seconds();
                const auto start = std::chrono::steady_clock::now();
                if (pattern == "one_read") {
                    read(iova, 0, TOTAL);
                } else {
                    for (size_t batch = 0; batch < BATCHES; batch++) {
                        queue_->submit(
                            std::vector<DmaRead>{{iova + batch * BATCH, batch * BATCH, BATCH, BANK0_ENDPOINT}}, batch);
                    }
                    wait_for(BATCHES);
                }
                const std::chrono::duration<double> wall = std::chrono::steady_clock::now() - start;
                const double cpu = thread_cpu_seconds() - cpu_before;
                const int64_t interrupts = interrupt_count() - interrupts_before;
                csv << pattern << "," << spin_us << "," << run << "," << TOTAL << "," << wall.count() << ","
                    << static_cast<double>(TOTAL) / wall.count() / 1e9 << "," << cpu << "," << 100 * cpu / wall.count()
                    << "," << interrupts << "\n";
                log_info(
                    tt::LogUMD,
                    "{}, spin {} us: {:.1f} GB/s, CPU {:.0f} %, {} interrupts.",
                    pattern,
                    spin_us,
                    static_cast<double>(TOTAL) / wall.count() / 1e9,
                    100 * cpu / wall.count(),
                    interrupts);
            }
        }
    }
}
