// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/pcie_dma/drisc_mover.hpp"

#include <elf.h>
#include <fmt/format.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

#include "tt-umd/driver_atomics.hpp"
#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/lock_manager.hpp"

namespace tt::umd {

namespace {

// DRISC (0,0) in NOC0 coordinates: the free subchannel of DRAM bank 0 on firmware with the original DRAM endpoint
// layout. With the relocated layout (0,0) runs the bank's MRISC instead.
const CoreCoord DRISC_CORE = CoreCoord(0, 0, CoreType::DRAM, CoordSystem::NOC0);
// NOC1 enters the tile through NIU1. The program switches NIU0 between NOC2AXI and stream mode when it starts and
// stops, and a host access in flight through NIU0 at that moment can hang the NOC.
constexpr NocId HOST_NOC = NocId::NOC1;

// Telemetry entry missing from TelemetryTag: one nibble per bank, the NOC2AXI port of the bank's MRISC. Bank 0's MRISC
// on port 2 is the original layout. Firmware older than 19.12 has no entry and always uses the original layout.
constexpr uint8_t TAG_GDDR_MRISC_NOC2AXI_PORT = 72;
constexpr uint32_t BANK0_MRISC_PORT_ORIGINAL_LAYOUT = 0x2;

// DRISC L1 as the NOC sees it: this tag reaches L1 in both NIU modes, where an untagged address reaches DRAM.
constexpr uint64_t L1_NOC_BASE = 0x20'0000'0000;
constexpr uint32_t L1_SIZE = 128 * 1024;
constexpr uint64_t RESET_PC_ADDR = 0xFFB1'4000;

constexpr auto START_TIMEOUT = std::chrono::seconds(2);

}  // namespace

DriscMover::L1Image DriscMover::read_elf(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    UMD_ASSERT(file, error::RuntimeError, "Cannot open " + path + ".");
    const std::vector<uint8_t> elf((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    Elf32_Ehdr ehdr{};
    UMD_ASSERT(elf.size() >= sizeof(ehdr), error::RuntimeError, path + " is too short to be an ELF file.");
    std::memcpy(&ehdr, elf.data(), sizeof(ehdr));
    UMD_ASSERT(
        std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) == 0 && ehdr.e_ident[EI_CLASS] == ELFCLASS32 &&
            ehdr.e_ident[EI_DATA] == ELFDATA2LSB && ehdr.e_machine == EM_RISCV,
        error::RuntimeError,
        path + " is not a little-endian RISC-V ELF32 file.");

    L1Image image = {ehdr.e_entry, {}};
    for (size_t i = 0; i < ehdr.e_phnum; i++) {
        const uint64_t phdr_offset = ehdr.e_phoff + i * ehdr.e_phentsize;
        Elf32_Phdr phdr{};
        UMD_ASSERT(
            phdr_offset + sizeof(phdr) <= elf.size(),
            error::RuntimeError,
            path + ": the program header table is truncated.");
        std::memcpy(&phdr, elf.data() + phdr_offset, sizeof(phdr));
        // Segments with nothing in the file are .bss, which the zeroed L1 already provides.
        if (phdr.p_type != PT_LOAD || phdr.p_filesz == 0) {
            continue;
        }
        UMD_ASSERT(
            phdr.p_offset + phdr.p_filesz <= elf.size(),
            error::RuntimeError,
            fmt::format("{}: segment {} is truncated.", path, i));
        UMD_ASSERT(
            phdr.p_paddr >= drisc_mover::CODE_BASE && phdr.p_paddr + phdr.p_filesz <= drisc_mover::CODE_END,
            error::RuntimeError,
            fmt::format(
                "{}: segment {} is outside L1 [0x{:x}, 0x{:x}).",
                path,
                i,
                drisc_mover::CODE_BASE,
                drisc_mover::CODE_END));
        const size_t image_offset = phdr.p_paddr - drisc_mover::CODE_BASE;
        image.bytes.resize(std::max(image.bytes.size(), image_offset + phdr.p_filesz), 0);
        std::copy_n(elf.begin() + phdr.p_offset, phdr.p_filesz, image.bytes.begin() + image_offset);
    }
    UMD_ASSERT(!image.bytes.empty(), error::RuntimeError, path + " has no loadable segments.");
    // Whole 64 B lines, the NOC's write granule.
    image.bytes.resize((image.bytes.size() + 63) / 64 * 64, 0);
    return image;
}

bool DriscMover::reaches(uint64_t host_address) { return (host_address & ~drisc_mover::HOST_ADDRESS_MASK) == 0; }

drisc_mover::Cmd DriscMover::command(uint32_t op, uint32_t size, uint64_t dram, uint64_t host) {
    return drisc_mover::Cmd{
        0,
        op,
        size,
        static_cast<uint32_t>(dram),
        static_cast<uint32_t>(dram >> 32),
        static_cast<uint32_t>(host),
        static_cast<uint32_t>(host >> 32),
        0};
}

std::string DriscMover::describe(const drisc_mover::Ctrl& c) {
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

DriscMover::DriscMover(TTDevice* tt_device, const L1Image& image, uint64_t host_done) : tt_device_(tt_device) {
    const int device_id = tt_device_->get_communication_device_id();
    const IODeviceType device_type = tt_device_->get_communication_device_type();
    LockManager::initialize_mutex(MutexType::DRISC_MOVER, device_id, device_type);
    lock_ = LockManager::try_acquire_mutex(MutexType::DRISC_MOVER, device_id, device_type);
    UMD_ASSERT(
        lock_.owns_lock(),
        error::RuntimeError,
        fmt::format("DRISC (0,0) of device {} is running another data mover program.", device_id));
    check_drisc_is_free();
    const SocDescriptor& soc = tt_device_->get_soc_descriptor();
    const CoreCoord drisc = soc.translate_coord_to(DRISC_CORE, CoordSystem::TRANSLATED);
    TargetIoWindowConfig target{};
    target.core_start = tt_xy_pair(drisc.x, drisc.y);
    target.addr = L1_NOC_BASE;
    target.noc = HOST_NOC;
    uc_ = tt_device_->create_io_window(target, HostIoWindowConfig{HostMemoryCaching::UC, L1_SIZE}, IoOrdering::STRICT);
    wc_ = tt_device_->create_io_window(target, HostIoWindowConfig{HostMemoryCaching::WC, L1_SIZE}, IoOrdering::STRICT);

    try {
        load_and_start(image);
        const CoreCoord pcie = soc.get_cores(CoreType::PCIE, CoordSystem::TRANSLATED).at(0);
        write_ctrl(offsetof(drisc_mover::Ctrl, host_done_lo), static_cast<uint32_t>(host_done));
        write_ctrl(offsetof(drisc_mover::Ctrl, host_done_hi), static_cast<uint32_t>(host_done >> 32));
        write_ctrl(offsetof(drisc_mover::Ctrl, pcie_xy), static_cast<uint32_t>((pcie.y << 6) | pcie.x));
        configure(DEFAULT_TXN_CONFIG);
    } catch (...) {
        // No destructor runs to stop a program left running here.
        tt_device_->assert_risc_reset(DRISC_CORE, RiscType::BRISC, HOST_NOC);
        throw;
    }
}

DriscMover::~DriscMover() {
    if (running_) {
        stop();
    }
}

bool DriscMover::stop(std::chrono::milliseconds timeout) {
    write_ctrl(offsetof(drisc_mover::Ctrl, stop), 1);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    uint32_t magic = read_ctrl().magic;
    while (magic != drisc_mover::MAGIC_STOPPED && std::chrono::steady_clock::now() < deadline) {
        magic = read_ctrl().magic;
    }
    // Held in reset, the DRISC writes no more to host memory, whether or not the program got to park.
    tt_device_->assert_risc_reset(DRISC_CORE, RiscType::BRISC, HOST_NOC);
    running_ = false;
    return magic == drisc_mover::MAGIC_STOPPED;
}

void DriscMover::configure(const TxnConfig& config) {
    write_ctrl(offsetof(drisc_mover::Ctrl, txn_size_d2h), config.txn_size_d2h);
    write_ctrl(offsetof(drisc_mover::Ctrl, txn_size_h2d), config.txn_size_h2d);
    write_ctrl(offsetof(drisc_mover::Ctrl, max_txns), config.max_txns);
}

void DriscMover::submit(std::vector<drisc_mover::Cmd> cmds) {
    for (size_t i = 0; i < cmds.size(); i++) {
        const uint32_t seq = issued_ + static_cast<uint32_t>(i);
        cmds[i].seq = seq;
        wc_->write_block(
            drisc_mover::RING_BASE + (seq % drisc_mover::RING_SLOTS) * sizeof(drisc_mover::Cmd),
            &cmds[i],
            sizeof(drisc_mover::Cmd));
    }
    // The write-combined slots must reach L1 before the doorbell, which goes through the other window. Both windows
    // are strictly ordered, so flushing the write-combining buffers is enough.
    tt_driver_atomics::sfence();
    issued_ += static_cast<uint32_t>(cmds.size());
    write_ctrl(offsetof(drisc_mover::Ctrl, doorbell), issued_);
}

drisc_mover::Ctrl DriscMover::read_ctrl() {
    drisc_mover::Ctrl ctrl{};
    uc_->read_aligned(drisc_mover::CTRL_BASE, &ctrl, sizeof(ctrl));
    return ctrl;
}

void DriscMover::write_ctrl(size_t field_offset, uint32_t value) {
    uc_->write32(drisc_mover::CTRL_BASE + field_offset, value);
}

drisc_mover::Wake DriscMover::read_wake() {
    drisc_mover::Wake wake{};
    uc_->read_aligned(drisc_mover::WAKE_BASE, &wake, sizeof(wake));
    return wake;
}

void DriscMover::set_raw_write_target(uint64_t addr, uint32_t data) {
    write_wake(offsetof(drisc_mover::Wake, addr_lo), static_cast<uint32_t>(addr));
    write_wake(offsetof(drisc_mover::Wake, addr_hi), static_cast<uint32_t>(addr >> 32));
    write_wake(offsetof(drisc_mover::Wake, data), data);
}

void DriscMover::kick() {
    kicks_++;
    raw_writes_++;
    write_wake(offsetof(drisc_mover::Wake, kick), kicks_);
}

void DriscMover::arm_wake(uint32_t ticket) {
    raw_writes_++;
    write_wake(offsetof(drisc_mover::Wake, wake), ticket);
}

void DriscMover::check_drisc_is_free() {
    FirmwareTelemetryReader* telemetry = tt_device_->get_firmware_telemetry_reader();
    if (telemetry->is_entry_available(TAG_GDDR_MRISC_NOC2AXI_PORT)) {
        UMD_ASSERT(
            (telemetry->read_entry(TAG_GDDR_MRISC_NOC2AXI_PORT) & 0xF) == BANK0_MRISC_PORT_ORIGINAL_LAYOUT,
            error::RuntimeError,
            "Bank 0's MRISC is not on port 2: this firmware relocated the DRAM endpoints, and (0,0) runs the MRISC.");
    }
    UMD_ASSERT(
        (telemetry->read_entry(TelemetryTag::ENABLED_GDDR) & 1) != 0,
        error::RuntimeError,
        "DRAM bank 0 is disabled on this card.");
}

void DriscMover::load_and_start(const L1Image& image) {
    UMD_ASSERT(image.entry == drisc_mover::CODE_BASE, error::RuntimeError, "The program must start at L1 0x100.");

    // The DRISC answers to the BRISC bit of the Tensix soft reset register.
    tt_device_->assert_risc_reset(DRISC_CORE, RiscType::BRISC, HOST_NOC);

    const std::vector<uint8_t> zeros(L1_SIZE, 0);
    tt_device_->write_to_device(zeros.data(), DRISC_CORE, L1_NOC_BASE, zeros.size(), HOST_NOC);
    tt_device_->write_to_device(
        image.bytes.data(), DRISC_CORE, L1_NOC_BASE + drisc_mover::CODE_BASE, image.bytes.size(), HOST_NOC);
    std::vector<uint8_t> readback(L1_SIZE, 0xA5);
    tt_device_->read_from_device(readback.data(), DRISC_CORE, L1_NOC_BASE, readback.size(), HOST_NOC);
    std::vector<uint8_t> expected = zeros;
    std::copy(image.bytes.begin(), image.bytes.end(), expected.begin() + drisc_mover::CODE_BASE);
    UMD_ASSERT(readback == expected, error::RuntimeError, "DRISC L1 does not read back as loaded.");

    tt_device_->write_to_device_reg(&image.entry, DRISC_CORE, RESET_PC_ADDR, sizeof(image.entry), HOST_NOC);
    uint32_t reset_pc = 0;
    tt_device_->read_from_device_reg(&reset_pc, DRISC_CORE, RESET_PC_ADDR, sizeof(reset_pc), HOST_NOC);
    UMD_ASSERT(
        reset_pc == image.entry, error::RuntimeError, fmt::format("The DRISC's reset PC reads 0x{:x}.", reset_pc));

    tt_device_->deassert_risc_reset(DRISC_CORE, RiscType::BRISC, false, HOST_NOC);
    running_ = true;
    const auto deadline = std::chrono::steady_clock::now() + START_TIMEOUT;
    uint32_t magic = 0;
    do {
        tt_device_->read_from_device(&magic, DRISC_CORE, L1_NOC_BASE + drisc_mover::CTRL_BASE, sizeof(magic), HOST_NOC);
    } while (magic != drisc_mover::MAGIC_ALIVE && std::chrono::steady_clock::now() < deadline);
    UMD_ASSERT(
        magic == drisc_mover::MAGIC_ALIVE,
        error::RuntimeError,
        magic == drisc_mover::MAGIC_BOOT ? "The program did not finish starting up." : "The program never started.");
    uint32_t abi_version = 0;
    tt_device_->read_from_device(
        &abi_version,
        DRISC_CORE,
        L1_NOC_BASE + drisc_mover::CTRL_BASE + offsetof(drisc_mover::Ctrl, abi),
        sizeof(abi_version),
        HOST_NOC);
    UMD_ASSERT(
        abi_version == drisc_mover::VERSION,
        error::RuntimeError,
        fmt::format("The program is ABI v{}, not v{}.", abi_version, drisc_mover::VERSION));
}

void DriscMover::write_wake(size_t field_offset, uint32_t value) {
    uc_->write32(drisc_mover::WAKE_BASE + field_offset, value);
}

}  // namespace tt::umd
