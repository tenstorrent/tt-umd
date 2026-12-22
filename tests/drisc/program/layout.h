// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// DRISC L1 layout and host protocol of the DRISC data mover program, ABI v6. The host mirrors it in
// tt-umd/src/tt_device/protocol/pcie_dma/drisc_mover.hpp (namespace drisc_mover); keep the two in sync.
//
// Versions: v4 added raw 4 B writes. v5 sends host address bits 57:36 too (main.c, NOC_PCIE_MASK); v4 dropped them,
// so it reached host memory only below 64 GiB. v6 adds drisc_done.wake, which a failure raises to the armed ticket.
//
// Host addresses (drisc_ctrl.host_done, drisc_cmd.host, drisc_wake.addr) take one of two forms, both decoded by the
// PCIe tile:
//   IOVA        Bit 60 clear: bits 57:0 go upstream untranslated, so the IOMMU sees the IOVA the host pinned the
//               buffer at (a physical address without an IOMMU). Needs nothing from the driver beyond the pinning.
//   NOC window  Bit 60 set: bits 57:0 are an offset into the driver's outbound iATU windows, one per host buffer
//               pinned or allocated with the NOC flag (16 per device). The driver hands this out as the buffer's NOC
//               address.
//
// L1 offset    Contents
// 0x00000      64 B left unused. UMD's DRAM barrier writes and reads DRAM address 0 through subchannel 0 of every
//              bank; once this tile's NIU0 is in stream mode, that access lands here.
// 0x00040      Control block, struct drisc_ctrl.
// 0x00100      Code and data. The host points the reset PC at 0x100, where _start is.
// 0x02000      Command ring: DRISC_RING_SLOTS x struct drisc_cmd.
// 0x02800      The 64 B struct drisc_done, staged here before each write to host memory.
// 0x02880      Raw 4 B writes (MSIs), struct drisc_wake. New in v4.
// 0x02900      16 B: the value of each raw write, staged at the destination's offset modulo 16.
// 0x03000      Arena: transfer buffers, to the end of L1 (128 KiB).
//
// The stack is in the DRISC's 8 KiB private RAM at 0xFFB0_0000, which the host never loads.
//
// Protocol. The host sets the configuration fields of drisc_ctrl before the first command. To submit, it writes
// struct drisc_cmd into ring slot (n % DRISC_RING_SLOTS), with seq = n, then raises doorbell to n + 1. Up to
// DRISC_RING_SLOTS commands may be outstanding. The DRISC completes commands in order; after each step forward it
// writes struct drisc_done to host memory (host_done), only once the data of every command it counts has been
// acknowledged (R) or written to DRAM (W).
//   D2H (R): bank 0 at dram -> host memory at host.
//   H2D (W): host memory at host -> bank 0 at dram.
// Inside, every command is cut into transactions of at most txn_size bytes, each with its own slice of the arena
// and its own NOC transaction ID (0 to max_txns - 1), so up to max_txns transactions are in flight across command
// boundaries. A bad command sets status, stops intake, and is reported once everything before it has finished.
//
// Raw writes: one 4 B NOC write of data to (PCIe tile, addr), the way ARC raises an MSI (tt-system-firmware
// pcie_msi.c). addr is a PCIe bus address in the IOVA form above, so the MSI address the host gave the device
// (0xFEEx_xxxx on x86) raises that interrupt. Two triggers, served one write at a time, each sent only once the
// previous one is acknowledged:
//   kick  Every increment sends one write, within 256 loop passes.
//   wake  A ticket T, non-zero: one write as soon as the command that brings done to T or past it has its done
//         record acknowledged, so the host can see the record before the interrupt. Then T is spent until the host
//         writes another value. A ticket already done when armed is sent within 256 loop passes, so the host may arm,
//         then recheck done, then sleep.
//         After a failure has been reported, done never reaches a later ticket. Then the record is written again with
//         drisc_done.wake raised to T before the write is sent, so a host that sleeps until wake reaches T (the
//         driver's counter wait) wakes and finds the failure.

#pragma once

#include <stdint.h>

#define DRISC_CTRL_BASE 0x40u
#define DRISC_CODE_BASE 0x100u
#define DRISC_CODE_END 0x2000u
#define DRISC_RING_BASE 0x2000u
#define DRISC_RING_SLOTS 64u  // Power of two.
#define DRISC_DONE_STAGE 0x2800u
#define DRISC_WAKE_BASE 0x2880u
#define DRISC_RAW_STAGE 0x2900u
#define DRISC_ARENA_BASE 0x3000u
#define DRISC_ARENA_SIZE 0x1D000u  // 118,784 B.

#define DRISC_MAX_TXNS 14u  // Transaction IDs 0-13 carry data.
#define DRISC_RAW_TID 14u   // Transaction ID of the raw 4 B writes.
#define DRISC_DONE_TID 15u  // Transaction ID of the drisc_done writes.

#define DRISC_ABI_VERSION 6u
#define DRISC_MAGIC_BOOT 0xD215B007u     // main() started; nothing else done yet.
#define DRISC_MAGIC_ALIVE 0xD215A11Eu    // Start-up done; serving the ring.
#define DRISC_MAGIC_STOPPED 0xD2155709u  // Stopped: NIU0 back in NOC2AXI mode, parked.

#define DRISC_OP_D2H 1u
#define DRISC_OP_H2D 2u

#define DRISC_OK 0u
#define DRISC_ERR_OP 1u      // Unknown op.
#define DRISC_ERR_ARGS 2u    // size, dram or host not a non-zero multiple of 64.
#define DRISC_ERR_CONFIG 3u  // txn_size or max_txns out of range.

struct drisc_ctrl {
    // DRISC, at start-up. The same fields at the same offsets as ABI v2.
    uint32_t magic;              // 0x00
    uint32_t abi;                // 0x04
    uint32_t heartbeat;          // 0x08 +1 every 256 loop passes.
    uint32_t ping;               // 0x0C Unused in v3.
    uint32_t pong;               // 0x10 Unused in v3.
    uint32_t pong_count;         // 0x14 Unused in v3.
    uint32_t wall_lo;            // 0x18 Wall clock, refreshed with the heartbeat.
    uint32_t wall_hi;            // 0x1C
    uint32_t noc_node_id[2];     // 0x20 NOC_NODE_ID of NIU0 and NIU1: x in bits 5:0, y in bits 11:6.
    uint32_t niu_cfg_0_boot[2];  // 0x28 NIU_CFG_0 as found. Bit 15 set: NOC2AXI. Clear: stream mode.
    uint32_t niu_cfg_0_run[2];   // 0x30 NIU_CFG_0 after start-up put NIU0 in stream mode.
    uint32_t csr_7c0_entry;      // 0x38 CSR 0x7C0 at entry. Bit 3 set: L1 data cache off.
    uint32_t csr_7c0_run;        // 0x3C
    uint32_t noc_id_logical;     // 0x40 NOC_ID_LOGICAL of NIU0: the coordinate read responses return to.
    uint32_t dma_attrs;          // 0x44 GDDR DMA global transfer attributes after start-up.
    // Host.
    uint32_t doorbell;      // 0x48 Commands written to the ring so far.
    uint32_t stop;          // 0x4C Non-zero: finish what was submitted, restore NIU0, park.
    uint32_t host_done_lo;  // 0x50 Host address of the 64 B struct drisc_done, either form. Multiple of 64.
    uint32_t host_done_hi;  // 0x54
    uint32_t pcie_xy;       // 0x58 PCIe tile, translated coordinates: x in bits 5:0, y in bits 11:6.
    uint32_t txn_size_d2h;  // 0x5C Transaction size of R, multiple of 64, 64 to DRISC_ARENA_SIZE / 2.
    uint32_t txn_size_h2d;  // 0x60 Transaction size of W, same range.
    uint32_t max_txns;      // 0x64 Transactions in flight, 1 to DRISC_MAX_TXNS.
    uint32_t rsvd0[2];      // 0x68
    // DRISC: state for diagnosis, refreshed with the heartbeat and on stopping.
    uint32_t cmds_seen;      // 0x70 Commands taken from the ring.
    uint32_t cmds_done;      // 0x74
    uint32_t status;         // 0x78 DRISC_OK or the first DRISC_ERR_*.
    uint32_t err_cmd;        // 0x7C Index of the command that failed.
    uint32_t txn_issued;     // 0x80 Transactions whose first leg was issued.
    uint32_t txn_moved;      // 0x84 Transactions whose second leg was issued.
    uint32_t txn_retired;    // 0x88
    uint32_t dma_reads;      // 0x8C GDDR DMA reads issued and not yet consumed.
    uint32_t dma_writes;     // 0x90 GDDR DMA writes issued and not yet retired.
    uint32_t arena_used;     // 0x94
    uint32_t niu_wr_ack;     // 0x98 NIU0 NIU_MST_WR_ACK_RECEIVED.
    uint32_t niu_wr_sent;    // 0x9C NIU0 NIU_MST_NONPOSTED_WR_REQ_SENT.
    uint32_t niu_rd_resp;    // 0xA0 NIU0 NIU_MST_RD_RESP_RECEIVED.
    uint32_t dma_status[2];  // 0xA4 GDDR DMA stream status registers.
    uint32_t loops;          // 0xAC Main-loop passes.
    uint32_t dma_wr_probe;   // 0xB0 Write stream status right after the first GDDR DMA write was issued.
    uint32_t rsvd1[3];       // 0xB4
};

_Static_assert(sizeof(struct drisc_ctrl) == 0xC0, "drisc_ctrl must fill 0x40-0xFF");

struct drisc_cmd {
    uint32_t seq;      // 0x00 Index of the command; the DRISC waits for it to match before reading the rest.
    uint32_t op;       // 0x04 DRISC_OP_*.
    uint32_t size;     // 0x08 Bytes, a non-zero multiple of 64.
    uint32_t dram_lo;  // 0x0C Offset in bank 0, the same address a NOC access through (0,11) uses. Multiple of 64.
    uint32_t dram_hi;  // 0x10
    uint32_t host_lo;  // 0x14 Host address, either form (header). Multiple of 64.
    uint32_t host_hi;  // 0x18
    uint32_t rsvd;     // 0x1C
};

_Static_assert(sizeof(struct drisc_cmd) == 32, "drisc_cmd is 32 B");
_Static_assert(DRISC_RING_BASE + DRISC_RING_SLOTS * sizeof(struct drisc_cmd) <= DRISC_DONE_STAGE, "ring overlap");

struct drisc_done {
    uint32_t magic;   // DRISC_MAGIC_ALIVE, so a written record cannot be mistaken for a cleared one.
    uint32_t done;    // Commands completed.
    uint32_t status;  // DRISC_OK or the first DRISC_ERR_*.
    uint32_t err_cmd;
    uint32_t ticks_lo;  // Wall-clock ticks of the newest completed command: taken from the ring to last ack.
    uint32_t ticks_hi;
    uint32_t wall_lo;  // Wall clock when this record was written.
    uint32_t wall_hi;
    uint32_t wake;  // What a sleeping host waits on: done, or after a failure the armed ticket. New in v6.
    uint32_t rsvd[7];
};

_Static_assert(sizeof(struct drisc_done) == 64, "drisc_done must be one 64 B NOC write");

struct drisc_wake {
    // Host. Set addr and data before the first kick or wake.
    uint32_t addr_lo;   // 0x00 4 B aligned. Host address, either form; an MSI address is the IOVA form.
    uint32_t addr_hi;   // 0x04
    uint32_t data;      // 0x08 For an MSI: the MSI data plus the vector.
    uint32_t kick;      // 0x0C Raw writes asked for.
    uint32_t wake;      // 0x10 Ticket; 0 = none.
    uint32_t rsvd0[3];  // 0x14
    // DRISC.
    uint32_t sent;       // 0x20 Raw writes sent, both triggers.
    uint32_t acked;      // 0x24 Of those, acknowledged by the PCIe tile.
    uint32_t woken;      // 0x28 Last ticket served.
    uint32_t wake_done;  // 0x2C Commands done when it was served.
    uint32_t rsvd1[4];   // 0x30
};

_Static_assert(sizeof(struct drisc_wake) == 64, "drisc_wake is 64 B");
_Static_assert(DRISC_DONE_STAGE + sizeof(struct drisc_done) <= DRISC_WAKE_BASE, "done stage overlap");
_Static_assert(DRISC_WAKE_BASE + sizeof(struct drisc_wake) <= DRISC_RAW_STAGE, "wake overlap");
