// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <elf.h>
#include <fmt/format.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "tt-umd/driver_atomics.hpp"
#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/sysmem_buffer.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/power_state.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/telemetry.hpp"

namespace tt::umd::drisc_test {

// The DRISC the tests drive: (0,0) in NOC0 coordinates, the free subchannel of DRAM bank 0 on firmware with the
// original DRAM endpoint layout. With the relocated layout (0,0) runs the bank's MRISC instead.
inline const CoreCoord DRISC_CORE = CoreCoord(0, 0, CoreType::DRAM, CoordSystem::NOC0);
// While the program runs, NIU0 of (0,0) is in stream mode and a host access through it reaches L1, not DRAM, so the
// host fills and checks bank 0 through the bank's NOC0 endpoint instead.
inline const CoreCoord BANK0_ENDPOINT = CoreCoord(0, 11, CoreType::DRAM, CoordSystem::NOC0);
// The host reaches the DRISC over NOC1, which enters the tile through NIU1. The program switches NIU0 between NOC2AXI
// and stream mode when it starts and stops, and a host access in flight through NIU0 at that moment can hang the NOC.
inline constexpr NocId HOST_NOC = NocId::NOC1;

// Telemetry entry missing from TelemetryTag: one nibble per bank, the NOC2AXI port of the bank's MRISC. Bank 0's MRISC
// on port 2 is the original layout. Firmware older than 19.12 has no entry and always uses the original layout.
inline constexpr uint8_t TAG_GDDR_MRISC_NOC2AXI_PORT = 72;
inline constexpr uint32_t BANK0_MRISC_PORT_ORIGINAL_LAYOUT = 0x2;

// DRISC L1 as the NOC sees it: this tag reaches L1 in both NIU modes, where an untagged address reaches DRAM.
inline constexpr uint64_t L1_NOC_BASE = 0x20'0000'0000;
inline constexpr uint32_t L1_SIZE = 128 * 1024;
inline constexpr uint64_t RESET_PC_ADDR = 0xFFB1'4000;

// Environment variables that point the tests at the DRISC program and, for the MSI tests, at the MSI the host
// assigned to the card (only root can read it from config space).
inline constexpr const char* ENV_ELF = "TT_UMD_DRISC_ELF";
inline constexpr const char* ENV_MSI_ADDR = "TT_UMD_MSI_ADDR";
inline constexpr const char* ENV_MSI_DATA = "TT_UMD_MSI_DATA";

// L1 layout and protocol of the DRISC data mover program, ABI v5 (its layout.h). Keep in sync.
//
// The host fills the configuration fields of Ctrl, then submits a command by writing it to ring slot n % RING_SLOTS
// with seq = n and raising Ctrl::doorbell to n + 1. The program completes commands in order and, once their data is
// acknowledged (R) or in DRAM (W), writes a Done record to host memory. A raw write is a 4 B NOC write of Wake::data to
// (PCIe tile, Wake::addr), which is how a device raises an MSI; it is sent once per Wake::kick increment, or once when
// command Wake::wake is done.
//
// Host addresses take one of two forms, both decoded by the PCIe tile from bits 57:0 and bit 60: an IOVA (bit 60
// clear), passed upstream untranslated, or a NOC window address (bit 60 set), translated by one of the KMD's iATU
// windows. ABI v5 is the first to send bits 57:36.
namespace mover {

inline constexpr uint32_t VERSION = 5;
// The host address bits the program sends: 57:0 and 60.
inline constexpr uint64_t HOST_ADDRESS_MASK = 0x13FF'FFFF'FFFF'FFFFULL;
inline constexpr uint32_t CTRL_BASE = 0x40;
inline constexpr uint32_t CODE_BASE = 0x100;
inline constexpr uint32_t CODE_END = 0x2000;
inline constexpr uint32_t RING_BASE = 0x2000;
inline constexpr uint32_t RING_SLOTS = 64;
inline constexpr uint32_t WAKE_BASE = 0x2880;
inline constexpr uint32_t MAX_TXNS = 14;

inline constexpr uint32_t MAGIC_BOOT = 0xD215'B007;
inline constexpr uint32_t MAGIC_ALIVE = 0xD215'A11E;
inline constexpr uint32_t MAGIC_STOPPED = 0xD215'5709;

inline constexpr uint32_t OP_D2H = 1;
inline constexpr uint32_t OP_H2D = 2;

inline constexpr uint32_t STATUS_OK = 0;

struct Ctrl {
    // Program, at start-up.
    uint32_t magic;
    uint32_t abi;
    uint32_t heartbeat;
    uint32_t unused0[3];
    uint32_t wall_lo;
    uint32_t wall_hi;
    uint32_t noc_node_id[2];
    uint32_t niu_cfg_0_boot[2];
    uint32_t niu_cfg_0_run[2];
    uint32_t csr_7c0_entry;
    uint32_t csr_7c0_run;
    uint32_t noc_id_logical;
    uint32_t dma_attrs;
    // Host.
    uint32_t doorbell;
    uint32_t stop;
    uint32_t host_done_lo;
    uint32_t host_done_hi;
    uint32_t pcie_xy;
    uint32_t txn_size_d2h;
    uint32_t txn_size_h2d;
    uint32_t max_txns;
    uint32_t rsvd0[2];
    // Program, for diagnosis.
    uint32_t cmds_seen;
    uint32_t cmds_done;
    uint32_t status;
    uint32_t err_cmd;
    uint32_t txn_issued;
    uint32_t txn_moved;
    uint32_t txn_retired;
    uint32_t dma_reads;
    uint32_t dma_writes;
    uint32_t arena_used;
    uint32_t niu_wr_ack;
    uint32_t niu_wr_sent;
    uint32_t niu_rd_resp;
    uint32_t dma_status[2];
    uint32_t loops;
    uint32_t dma_wr_probe;
    uint32_t rsvd1[3];
};

static_assert(sizeof(Ctrl) == 0xC0);
static_assert(offsetof(Ctrl, doorbell) == 0x48);
static_assert(offsetof(Ctrl, cmds_seen) == 0x70);

struct Cmd {
    uint32_t seq;
    uint32_t op;
    uint32_t size;  // Non-zero multiple of 64, as are both addresses.
    uint32_t dram_lo;
    uint32_t dram_hi;
    uint32_t host_lo;  // NOC address of host memory.
    uint32_t host_hi;
    uint32_t rsvd;
};

static_assert(sizeof(Cmd) == 32);

struct Done {
    uint32_t magic;
    uint32_t done;
    uint32_t status;
    uint32_t err_cmd;
    uint32_t ticks_lo;
    uint32_t ticks_hi;
    uint32_t wall_lo;
    uint32_t wall_hi;
    uint32_t rsvd[8];
};

static_assert(sizeof(Done) == 64);

struct Wake {
    // Host.
    uint32_t addr_lo;
    uint32_t addr_hi;
    uint32_t data;
    uint32_t kick;
    uint32_t wake;
    uint32_t rsvd0[3];
    // Program.
    uint32_t sent;
    uint32_t acked;
    uint32_t woken;
    uint32_t wake_done;
    uint32_t rsvd1[4];
};

static_assert(sizeof(Wake) == 64);
static_assert(offsetof(Wake, sent) == 0x20);

}  // namespace mover

// Test data whose every word depends on its byte offset in the transfer, so data that lands in the wrong place cannot
// pass for right.
inline uint32_t pattern_word(uint32_t seed, uint64_t byte_offset) {
    uint32_t v = static_cast<uint32_t>(byte_offset / sizeof(uint32_t)) ^ seed;
    v *= 0x9E37'79B1u;
    return v ^ (v >> 15);
}

inline void fill_pattern(void* dst, size_t size, uint32_t seed, uint64_t offset = 0) {
    auto* words = static_cast<uint32_t*>(dst);
    for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
        words[i] = pattern_word(seed, offset + i * sizeof(uint32_t));
    }
}

inline constexpr size_t NO_MISMATCH = std::numeric_limits<size_t>::max();

// Byte offset of the first word that differs from the pattern, or NO_MISMATCH.
inline size_t find_pattern_mismatch(const void* src, size_t size, uint32_t seed, uint64_t offset = 0) {
    const auto* words = static_cast<const uint32_t*>(src);
    for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
        if (words[i] != pattern_word(seed, offset + i * sizeof(uint32_t))) {
            return i * sizeof(uint32_t);
        }
    }
    return NO_MISMATCH;
}

// The program's loadable segments, placed in one zero-filled image of L1 from CODE_BASE, so that it goes to the
// device in a single write.
struct L1Image {
    uint32_t entry;
    std::vector<uint8_t> bytes;
};

inline L1Image read_program(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("Cannot open " + path + ".");
    }
    const std::vector<uint8_t> elf((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    Elf32_Ehdr ehdr{};
    if (elf.size() < sizeof(ehdr)) {
        throw std::runtime_error(path + " is too short to be an ELF file.");
    }
    std::memcpy(&ehdr, elf.data(), sizeof(ehdr));
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 || ehdr.e_ident[EI_CLASS] != ELFCLASS32 ||
        ehdr.e_ident[EI_DATA] != ELFDATA2LSB || ehdr.e_machine != EM_RISCV) {
        throw std::runtime_error(path + " is not a little-endian RISC-V ELF32 file.");
    }

    L1Image image = {ehdr.e_entry, {}};
    for (size_t i = 0; i < ehdr.e_phnum; i++) {
        const uint64_t phdr_offset = ehdr.e_phoff + i * ehdr.e_phentsize;
        Elf32_Phdr phdr{};
        if (phdr_offset + sizeof(phdr) > elf.size()) {
            throw std::runtime_error(path + ": the program header table is truncated.");
        }
        std::memcpy(&phdr, elf.data() + phdr_offset, sizeof(phdr));
        // Segments with nothing in the file are .bss, which the zeroed L1 already provides.
        if (phdr.p_type != PT_LOAD || phdr.p_filesz == 0) {
            continue;
        }
        if (phdr.p_offset + phdr.p_filesz > elf.size()) {
            throw std::runtime_error(fmt::format("{}: segment {} is truncated.", path, i));
        }
        if (phdr.p_paddr < mover::CODE_BASE || phdr.p_paddr + phdr.p_filesz > mover::CODE_END) {
            throw std::runtime_error(fmt::format(
                "{}: segment {} is outside L1 [0x{:x}, 0x{:x}).", path, i, mover::CODE_BASE, mover::CODE_END));
        }
        const size_t image_offset = phdr.p_paddr - mover::CODE_BASE;
        image.bytes.resize(std::max(image.bytes.size(), image_offset + phdr.p_filesz), 0);
        std::copy_n(elf.begin() + phdr.p_offset, phdr.p_filesz, image.bytes.begin() + image_offset);
    }
    if (image.bytes.empty()) {
        throw std::runtime_error(path + " has no loadable segments.");
    }
    // Whole 64 B lines, the NOC's write granule.
    image.bytes.resize((image.bytes.size() + 63) / 64 * 64, 0);
    return image;
}

// Runs the DRISC data mover program on DRISC (0,0) of the first card, for the length of one test.
//
// Skips unless TT_UMD_DRISC_ELF names the program, the card is a Blackhole with (0,0) free and the IOMMU is on: the
// host buffers are pinned in 4 KiB pages, which needs the IOMMU.
class DriscTest : public ::testing::Test {
public:
    // How the program cuts commands into transactions, each with its own share of the L1 arena and its own NOC
    // transaction ID: the size of R and W transactions, and how many may be in flight.
    struct TxnConfig {
        uint32_t txn_size_d2h;
        uint32_t txn_size_h2d;
        uint32_t max_txns;
    };

    // The fastest setting measured on a p150 with a Gen5 x16 link.
    static constexpr TxnConfig DEFAULT_TXN_CONFIG = {32 * 1024, 16 * 1024, mover::MAX_TXNS};

protected:
    // Regions of bank 0 the tests read from and write to.
    static constexpr uint64_t READ_SRC = 0x4000'0000;
    static constexpr uint64_t WRITE_DST = 0x8000'0000;

    void SetUp() override {
        const char* elf_path = std::getenv(ENV_ELF);
        if (elf_path == nullptr) {
            GTEST_SKIP() << "Set " << ENV_ELF << " to the DRISC data mover program's ELF.";
        }
        const std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No PCIe-attached Tenstorrent device.";
        }
        if (!PCIDevice(pci_device_ids.at(0)).is_iommu_enabled()) {
            GTEST_SKIP() << "The IOMMU is off.";
        }
        tt_device_ = create_tt_device(pci_device_ids.at(0));
        if (tt_device_->get_arch() != tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "DRISCs exist only on Blackhole.";
        }
        tt_device_->set_power_state(PowerState::HIGH);
        tt_device_->init_tt_device();
        // The power state leaves AICLK alone; the program's throughput depends on it being at its maximum.
        tt_device_->set_clock_state(ClockState::BUSY);
        ASSERT_NO_FATAL_FAILURE(check_drisc_is_free());

        ASSERT_NO_FATAL_FAILURE(load_and_start(read_program(elf_path)));

        const CoreCoord drisc =
            tt_device_->get_soc_descriptor().translate_coord_to(DRISC_CORE, CoordSystem::TRANSLATED);
        TargetIoWindowConfig target{};
        target.core_start = tt_xy_pair(drisc.x, drisc.y);
        target.addr = L1_NOC_BASE;
        target.noc = HOST_NOC;
        uc_ = tt_device_->create_io_window(
            target, HostIoWindowConfig{HostMemoryCaching::UC, L1_SIZE}, IoOrdering::STRICT);
        wc_ = tt_device_->create_io_window(
            target, HostIoWindowConfig{HostMemoryCaching::WC, L1_SIZE}, IoOrdering::STRICT);
        ASSERT_TRUE(uc_ && wc_) << "No host window onto DRISC L1.";

        done_buf_ = &host_buffer(4096);
        std::memset(done_buf_->get_va(), 0, done_buf_->get_size());
        const uint64_t done_noc = done_buf_->get_noc_address().value();
        const CoreCoord pcie =
            tt_device_->get_soc_descriptor().get_cores(CoreType::PCIE, CoordSystem::TRANSLATED).at(0);
        write_ctrl(offsetof(mover::Ctrl, host_done_lo), static_cast<uint32_t>(done_noc));
        write_ctrl(offsetof(mover::Ctrl, host_done_hi), static_cast<uint32_t>(done_noc >> 32));
        write_ctrl(offsetof(mover::Ctrl, pcie_xy), static_cast<uint32_t>((pcie.y << 6) | pcie.x));
        configure(DEFAULT_TXN_CONFIG);
    }

    void TearDown() override {
        if (tt_device_ == nullptr) {
            return;
        }
        // The DRISC must stop writing to host memory before the buffers are unpinned.
        if (drisc_released_) {
            stop_program();
        }
        uc_.reset();
        wc_.reset();
        done_buf_ = nullptr;
        host_buffers_.clear();
        tt_device_->set_clock_state(ClockState::IDLE);
        tt_device_->set_power_state(PowerState::LOW);
    }

    // A pinned host buffer the DRISC can reach through its NOC window address, held until the program has stopped.
    SysmemBuffer& host_buffer(size_t size) {
        SysmemBuffer& buffer = pinned_buffer(size, true);
        check_reach(buffer.get_noc_address().value());
        return buffer;
    }

    // A pinned host buffer without a NOC window: the DRISC reaches it through its IOVA. Held until the program has
    // stopped.
    SysmemBuffer& iova_buffer(size_t size) {
        SysmemBuffer& buffer = pinned_buffer(size, false);
        check_reach(buffer.get_iova());
        return buffer;
    }

    // Asks the program to finish what was submitted, put NIU0 back in NOC2AXI mode and park; then holds it in reset.
    void stop_program() {
        if (uc_) {
            write_ctrl(offsetof(mover::Ctrl, stop), 1);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            mover::Ctrl ctrl = read_ctrl();
            while (ctrl.magic != mover::MAGIC_STOPPED && std::chrono::steady_clock::now() < deadline) {
                ctrl = read_ctrl();
            }
            EXPECT_EQ(ctrl.magic, mover::MAGIC_STOPPED) << "The program did not stop. " << describe(ctrl);
        }
        tt_device_->assert_risc_reset(DRISC_CORE, RiscType::BRISC, HOST_NOC);
        drisc_released_ = false;
    }

    // Takes effect from the next command that starts with no transaction in flight.
    void configure(const TxnConfig& config) {
        write_ctrl(offsetof(mover::Ctrl, txn_size_d2h), config.txn_size_d2h);
        write_ctrl(offsetof(mover::Ctrl, txn_size_h2d), config.txn_size_h2d);
        write_ctrl(offsetof(mover::Ctrl, max_txns), config.max_txns);
    }

    static mover::Cmd command(uint32_t op, uint32_t size, uint64_t dram, uint64_t host_noc) {
        return mover::Cmd{
            0,
            op,
            size,
            static_cast<uint32_t>(dram),
            static_cast<uint32_t>(dram >> 32),
            static_cast<uint32_t>(host_noc),
            static_cast<uint32_t>(host_noc >> 32),
            0};
    }

    // Writes the commands to the ring, numbered from issued(), then rings the doorbell once. The caller keeps at most
    // RING_SLOTS commands outstanding.
    void submit(std::vector<mover::Cmd> cmds) {
        for (size_t i = 0; i < cmds.size(); i++) {
            const uint32_t seq = issued_ + static_cast<uint32_t>(i);
            cmds[i].seq = seq;
            wc_->write_block(
                mover::RING_BASE + (seq % mover::RING_SLOTS) * sizeof(mover::Cmd), &cmds[i], sizeof(mover::Cmd));
        }
        // The write-combined slots must reach L1 before the doorbell, which goes through the other window. Both
        // windows are strictly ordered, so flushing the write-combining buffers is enough.
        tt_driver_atomics::sfence();
        issued_ += static_cast<uint32_t>(cmds.size());
        write_ctrl(offsetof(mover::Ctrl, doorbell), issued_);
    }

    // Waits until every submitted command is done. On an error or a timeout, adds a failure with the program's state.
    bool wait_done(std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (done_count() != issued_ && done_record()->status == mover::STATUS_OK &&
               std::chrono::steady_clock::now() < deadline) {
        }
        if (done_count() == issued_ && done_record()->status == mover::STATUS_OK) {
            return true;
        }
        ADD_FAILURE() << "Done " << done_count() << " of " << issued_ << ", status " << done_record()->status
                      << " at command " << done_record()->err_cmd << ". " << describe(read_ctrl());
        return false;
    }

    bool run(std::vector<mover::Cmd> cmds) {
        submit(std::move(cmds));
        return wait_done();
    }

    uint32_t issued() const { return issued_; }

    volatile mover::Done* done_record() const { return static_cast<volatile mover::Done*>(done_buf_->get_va()); }

    uint32_t done_count() const { return done_record()->done; }

    void fill_dram(uint64_t addr, uint32_t size, uint32_t seed, uint64_t pattern_offset = 0) {
        std::vector<uint32_t> words(size / sizeof(uint32_t));
        fill_pattern(words.data(), size, seed, pattern_offset);
        tt_device_->write_to_device(words.data(), BANK0_ENDPOINT, addr, size);
    }

    size_t find_dram_mismatch(uint64_t addr, uint32_t size, uint32_t seed, uint64_t pattern_offset = 0) {
        std::vector<uint32_t> words(size / sizeof(uint32_t));
        tt_device_->read_from_device(words.data(), BANK0_ENDPOINT, addr, size);
        return find_pattern_mismatch(words.data(), size, seed, pattern_offset);
    }

    mover::Ctrl read_ctrl() {
        mover::Ctrl ctrl{};
        uc_->read_aligned(mover::CTRL_BASE, &ctrl, sizeof(ctrl));
        return ctrl;
    }

    void write_ctrl(size_t field_offset, uint32_t value) { uc_->write32(mover::CTRL_BASE + field_offset, value); }

    // Raw writes. The PCIe tile acknowledges each one: an acknowledged write has left the chip, not yet reached the
    // host.
    mover::Wake read_wake() {
        mover::Wake wake{};
        uc_->read_aligned(mover::WAKE_BASE, &wake, sizeof(wake));
        return wake;
    }

    void set_raw_write_target(uint64_t addr, uint32_t data) {
        write_wake(offsetof(mover::Wake, addr_lo), static_cast<uint32_t>(addr));
        write_wake(offsetof(mover::Wake, addr_hi), static_cast<uint32_t>(addr >> 32));
        write_wake(offsetof(mover::Wake, data), data);
    }

    // Sends one raw write and waits until the PCIe tile acknowledges it.
    bool kick() {
        kicks_++;
        raw_writes_++;
        write_wake(offsetof(mover::Wake, kick), kicks_);
        return wait_raw_writes_acked();
    }

    // Asks for one raw write once command `ticket` is done, counting from 1.
    void arm_wake(uint32_t ticket) {
        raw_writes_++;
        write_wake(offsetof(mover::Wake, wake), ticket);
    }

    bool wait_raw_writes_acked(std::chrono::milliseconds timeout = std::chrono::seconds(1)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        mover::Wake wake = read_wake();
        while ((wake.sent != raw_writes_ || wake.acked != raw_writes_) && std::chrono::steady_clock::now() < deadline) {
            wake = read_wake();
        }
        if (wake.sent == raw_writes_ && wake.acked == raw_writes_) {
            return true;
        }
        ADD_FAILURE() << "Expected " << raw_writes_ << " raw writes sent and acknowledged; the program sent "
                      << wake.sent << " and has " << wake.acked << " acknowledged. " << describe(read_ctrl());
        return false;
    }

    std::unique_ptr<TTDevice> tt_device_;
    SysmemBuffer* done_buf_ = nullptr;

private:
    // Refuses to run unless (0,0) is bank 0's free subchannel and bank 0 is enabled.
    SysmemBuffer& pinned_buffer(size_t size, bool bind_to_noc) {
        host_buffers_.push_back(tt_device_->get_system_memory_allocator()->allocate_buffer(size, bind_to_noc));
        return *host_buffers_.back();
    }

    static void check_reach(uint64_t host_address) {
        if ((host_address & ~mover::HOST_ADDRESS_MASK) != 0) {
            throw std::runtime_error(fmt::format("Host address 0x{:x} is out of the DRISC's reach.", host_address));
        }
    }

    void check_drisc_is_free() {
        FirmwareTelemetryReader* telemetry = tt_device_->get_firmware_telemetry_reader();
        if (telemetry->is_entry_available(TAG_GDDR_MRISC_NOC2AXI_PORT)) {
            ASSERT_EQ(telemetry->read_entry(TAG_GDDR_MRISC_NOC2AXI_PORT) & 0xF, BANK0_MRISC_PORT_ORIGINAL_LAYOUT)
                << "Bank 0's MRISC is not on port 2: this firmware relocated the DRAM endpoints, and (0,0) runs the "
                   "MRISC.";
        }
        ASSERT_TRUE(telemetry->read_entry(TelemetryTag::ENABLED_GDDR) & 1) << "DRAM bank 0 is disabled on this card.";
    }

    // Holds the DRISC in reset, zeroes its L1, loads the image, points the reset PC at its entry, releases the DRISC
    // and waits for the program to come up. Every step is read back.
    void load_and_start(const L1Image& image) {
        ASSERT_EQ(image.entry, mover::CODE_BASE) << "The program must start at L1 0x100.";

        // The DRISC answers to the BRISC bit of the Tensix soft reset register.
        tt_device_->assert_risc_reset(DRISC_CORE, RiscType::BRISC, HOST_NOC);

        const std::vector<uint8_t> zeros(L1_SIZE, 0);
        tt_device_->write_to_device(zeros.data(), DRISC_CORE, L1_NOC_BASE, zeros.size(), HOST_NOC);
        tt_device_->write_to_device(
            image.bytes.data(), DRISC_CORE, L1_NOC_BASE + mover::CODE_BASE, image.bytes.size(), HOST_NOC);
        std::vector<uint8_t> readback(L1_SIZE, 0xA5);
        tt_device_->read_from_device(readback.data(), DRISC_CORE, L1_NOC_BASE, readback.size(), HOST_NOC);
        std::vector<uint8_t> expected = zeros;
        std::copy(image.bytes.begin(), image.bytes.end(), expected.begin() + mover::CODE_BASE);
        ASSERT_EQ(readback, expected) << "DRISC L1 does not read back as loaded.";

        tt_device_->write_to_device_reg(&image.entry, DRISC_CORE, RESET_PC_ADDR, sizeof(image.entry), HOST_NOC);
        uint32_t reset_pc = 0;
        tt_device_->read_from_device_reg(&reset_pc, DRISC_CORE, RESET_PC_ADDR, sizeof(reset_pc), HOST_NOC);
        ASSERT_EQ(reset_pc, image.entry);

        tt_device_->deassert_risc_reset(DRISC_CORE, RiscType::BRISC, false, HOST_NOC);
        drisc_released_ = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        uint32_t magic = 0;
        do {
            tt_device_->read_from_device(&magic, DRISC_CORE, L1_NOC_BASE + mover::CTRL_BASE, sizeof(magic), HOST_NOC);
        } while (magic != mover::MAGIC_ALIVE && std::chrono::steady_clock::now() < deadline);
        ASSERT_EQ(magic, mover::MAGIC_ALIVE)
            << (magic == mover::MAGIC_BOOT ? "The program did not finish starting up." : "The program never started.");
        uint32_t abi_version = 0;
        tt_device_->read_from_device(
            &abi_version,
            DRISC_CORE,
            L1_NOC_BASE + mover::CTRL_BASE + offsetof(mover::Ctrl, abi),
            sizeof(abi_version),
            HOST_NOC);
        ASSERT_EQ(abi_version, mover::VERSION) << "The ELF is not the ABI v" << mover::VERSION << " program.";
    }

    void write_wake(size_t field_offset, uint32_t value) { uc_->write32(mover::WAKE_BASE + field_offset, value); }

    static std::string describe(const mover::Ctrl& c) {
        return fmt::format(
            "Program: magic 0x{:08x}, doorbell {}, seen {}, done {}, status {}, transactions issued {} moved {} "
            "retired {}, GDDR DMA reads {} writes {}, NIU0 acks {} sent {} read responses {}.",
            c.magic,
            c.doorbell,
            c.cmds_seen,
            c.cmds_done,
            c.status,
            c.txn_issued,
            c.txn_moved,
            c.txn_retired,
            c.dma_reads,
            c.dma_writes,
            c.niu_wr_ack,
            c.niu_wr_sent,
            c.niu_rd_resp);
    }

    std::unique_ptr<IoWindow> uc_;
    std::unique_ptr<IoWindow> wc_;
    std::vector<std::unique_ptr<SysmemBuffer>> host_buffers_;
    bool drisc_released_ = false;
    uint32_t issued_ = 0;
    uint32_t kicks_ = 0;
    uint32_t raw_writes_ = 0;
};

}  // namespace tt::umd::drisc_test
