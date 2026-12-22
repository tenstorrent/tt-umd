// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "tt-umd-utils/mutex_interface.hpp"

namespace tt::umd {

class IoWindow;
class TTDevice;

/**
 * L1 layout and host protocol of the DRISC data mover program, ABI v6. The program keeps its side in
 * tests/drisc/program/layout.h; keep the two in sync.
 *
 * The host fills the configuration fields of Ctrl, then submits a command by writing it to ring slot n % RING_SLOTS
 * with seq = n and raising Ctrl::doorbell to n + 1. The program completes commands in order and, once their data is
 * acknowledged (R) or in DRAM (W), writes a Done record to host memory. A raw write is a 4 B NOC write of Wake::data to
 * (PCIe tile, Wake::addr), which is how a device raises an MSI; it is sent once per Wake::kick increment, or once when
 * command Wake::wake is done. Done::wake follows Done::done, except that once the program has failed it is raised to
 * the armed ticket, whose raw write is then sent: a host sleeping until Done::wake reaches its ticket wakes and finds
 * the failure.
 *
 * Host addresses take one of two forms, both decoded by the PCIe tile from bits 57:0 and bit 60: an IOVA (bit 60
 * clear), passed upstream untranslated, or a NOC window address (bit 60 set), translated by one of the KMD's iATU
 * windows. ABI v5 is the first to send bits 57:36.
 */
namespace drisc_mover {

inline constexpr uint32_t VERSION = 6;
/** The host address bits the program sends: 57:0 and 60. */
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
    uint32_t host_lo;  // Host address, either form.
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
    uint32_t wake;
    uint32_t rsvd[7];
};

static_assert(sizeof(Done) == 64);
static_assert(offsetof(Done, wake) == 0x20);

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

}  // namespace drisc_mover

/**
 * The host side of the DRISC data mover program on DRISC (0,0), the RISC-V core in DRAM bank 0's tile: loads the
 * program into the DRISC's L1, starts it, feeds its command ring, drives its raw writes and stops it.
 *
 * The program itself is built outside UMD; read_elf() takes it from an ELF file.
 *
 * While the program runs, a NOC0 access to (0,0) reaches the DRISC's L1, not DRAM; reach bank 0 through another of
 * its endpoints, such as (0,11).
 *
 * Not thread-safe.
 */
class DriscMover {
public:
    /** Environment variable that names the program's ELF file. */
    static constexpr const char* ENV_ELF = "TT_UMD_DRISC_ELF";

    /** The program's loadable segments in one zero-filled image of L1 from CODE_BASE, written in one go. */
    struct L1Image {
        uint32_t entry = 0;
        std::vector<uint8_t> bytes;
    };

    /**
     * How the program cuts commands into transactions, each with its own share of the L1 arena and its own NOC
     * transaction ID: the size of R and W transactions, and how many may be in flight.
     */
    struct TxnConfig {
        uint32_t txn_size_d2h;
        uint32_t txn_size_h2d;
        uint32_t max_txns;
    };

    /** The fastest setting measured on a p150 with a Gen5 x16 link. */
    static constexpr TxnConfig DEFAULT_TXN_CONFIG = {32 * 1024, 16 * 1024, drisc_mover::MAX_TXNS};

    /**
     * Reads a little-endian RISC-V ELF32 program whose loadable segments all lie in [CODE_BASE, CODE_END).
     * @throws error::RuntimeError if the file can't be read or isn't such a program.
     */
    static L1Image read_elf(const std::string& path);

    /** Whether the program can reach host address @p host_address. */
    static bool reaches(uint64_t host_address);

    /** A command, numbered by submit(). */
    static drisc_mover::Cmd command(uint32_t op, uint32_t size, uint64_t dram, uint64_t host);

    /** The program's state, in one line for error messages. */
    static std::string describe(const drisc_mover::Ctrl& ctrl);

    /**
     * Loads @p image into the DRISC, starts it and configures it with DEFAULT_TXN_CONFIG. Every load step is read
     * back.
     * @param tt_device A Blackhole device. Must outlive this object.
     * @param host_done Host address, either form, of the 64 B the program writes its Done record to. Must stay
     *        pinned until the program has stopped.
     * @throws error::RuntimeError if another DriscMover, in this process or another, holds the DRISC; if the DRISC
     *         isn't free on this card; or if the program doesn't come up as ABI VERSION, in which case the DRISC is
     *         held in reset.
     */
    DriscMover(TTDevice* tt_device, const L1Image& image, uint64_t host_done);

    /** Stops the program if it is running. */
    ~DriscMover();

    DriscMover(const DriscMover&) = delete;
    DriscMover& operator=(const DriscMover&) = delete;
    DriscMover(DriscMover&&) = delete;
    DriscMover& operator=(DriscMover&&) = delete;

    /**
     * Asks the program to finish what was submitted, put NIU0 back in NOC2AXI mode and park, then holds the DRISC in
     * reset either way. Afterwards L1 can still be read.
     * @return Whether the program reported that it stopped within @p timeout.
     */
    bool stop(std::chrono::milliseconds timeout = std::chrono::milliseconds(500));

    /** Whether the DRISC is out of reset. */
    bool running() const { return running_; }

    /**
     * Forgets the program without touching the device again, for after the device was reset: the reset stopped the
     * program, and the device's windows are gone, so stop() could not run.
     */
    void abandon() { running_ = false; }

    /** Takes effect from the next command that starts with no transaction in flight. */
    void configure(const TxnConfig& config);

    /**
     * Writes the commands to the ring, numbered from issued(), then rings the doorbell once. The caller keeps at most
     * RING_SLOTS commands outstanding.
     */
    void submit(std::vector<drisc_mover::Cmd> cmds);

    /** Commands submitted so far. */
    uint32_t issued() const { return issued_; }

    drisc_mover::Ctrl read_ctrl();

    void write_ctrl(size_t field_offset, uint32_t value);

    /** The raw write state. The PCIe tile acknowledges each raw write once it has left the chip. */
    drisc_mover::Wake read_wake();

    /** Where raw writes go, and what they write. For an MSI: the MSI address, and the MSI data plus the vector. */
    void set_raw_write_target(uint64_t addr, uint32_t data);

    /** Asks for one raw write now. */
    void kick();

    /** Asks for one raw write once command @p ticket is done, counting from 1. */
    void arm_wake(uint32_t ticket);

    /** Raw writes asked for so far, by kick() and arm_wake(). */
    uint32_t raw_writes() const { return raw_writes_; }

private:
    void check_drisc_is_free();

    void load_and_start(const L1Image& image);

    void write_wake(size_t field_offset, uint32_t value);

    TTDevice* tt_device_;
    // Released after the destructor has stopped the program.
    std::unique_lock<MutexInterface> lock_;
    std::unique_ptr<IoWindow> uc_;
    std::unique_ptr<IoWindow> wc_;
    bool running_ = false;
    uint32_t issued_ = 0;
    uint32_t kicks_ = 0;
    uint32_t raw_writes_ = 0;
};

}  // namespace tt::umd
