// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The DRISC data mover program that UMD's DriscMover loads. At start-up it puts NIU0 in stream mode, then serves the
// command ring of layout.h with a loop that never waits on a transfer. Each pass:
//   1. takes new commands and issues the first leg of their transactions, while transaction IDs and arena space last;
//   2. retires the oldest transactions whose second leg has finished, and tells the host about finished commands;
//   3. issues the second leg of the oldest transactions whose first leg has landed.
// After a done record and every 256 passes it also sends any raw 4 B write the host asked for (MSIs, layout.h).
//   R: GDDR DMA read (stream 0) bank 0 -> L1, then NOC writes L1 -> host tagged with the transaction's ID.
//   W: NOC reads host -> L1 tagged with the transaction's ID, then GDDR DMA write (stream 1) L1 -> bank 0.
// A DMA stream finishes requests in issue order, and both DMA legs are issued in transaction order, so the oldest
// request on a stream is done once fewer requests are outstanding than were issued. NOC completion is per transaction
// ID: NIU_MST_REQS_OUTSTANDING_ID(id) counts reads still without a response and writes still without an ack.

#include <stddef.h>
#include <stdint.h>

#include "layout.h"

#define COMPILE_FOR_DRISC  // gddr_dma_regs.h is empty without it.
#include "gddr_dma_regs.h"
#include "noc/noc_parameters.h"

// tt-metal tt_metal/hw/inc/internal/tt-1xx/blackhole/tensix.h:228-229. Reading the low word latches the high word.
#define RISCV_DEBUG_REG_WALL_CLOCK_L 0xFFB121F0u
#define RISCV_DEBUG_REG_WALL_CLOCK_H 0xFFB121F8u

// LO holds address bits 31:0, MID bits 63:32, HI the x-y coordinate (tt-metal noc_nonblocking_api.h:76-88). Every
// address in MID is host memory, behind the PCIe tile, which decodes bits 57:0 and bit 60:
//   bit 60 clear: bits 57:0 go upstream untranslated, as a PCIe bus address: an IOVA, or the MSI address.
//   bit 60 set:   bits 57:0 are an offset into the driver's outbound iATU windows, each onto one host buffer.
// The mask keeps those bits and drops 59:58 and 63:61, which reach other PCIe tile targets (the DBI is at
// 0xF800_0000_0000_0000). tt-metal masks MID with 0x1000000F instead, keeping only bits 35:32 and 60, because it packs
// addresses into 36 bits as on Wormhole; ABI v4 copied that, so it reached host memory only below 64 GiB.
#define NOC_TARG_ADDR_COORDINATE NOC_TARG_ADDR_HI
#define NOC_RET_ADDR_COORDINATE NOC_RET_ADDR_HI
#define NOC_PCIE_MASK 0x13FFFFFFu

#define NOC 0u
#define WR_CMD_BUF 0u  // Every write, data and done records alike, so they leave L1 in issue order.
#define RD_CMD_BUF 1u
#define NOC_VC 1u  // NOC_UNICAST_WRITE_VC, and the default read VC (dataflow_api_common.h:57-62).

#define DMA_READ_STREAM 0u
#define DMA_WRITE_STREAM 1u

#define POLL_MASK 255u  // Heartbeat, diagnostics and the stop flag every 256 loop passes.

#define REG32(addr) (*(volatile uint32_t*)(uintptr_t)(addr))

// GCC may emit calls to these even in freestanding code; there is no libc.
void* memset(void* dst, int value, size_t n) {
    uint8_t* d = dst;
    while (n--) {
        *d++ = (uint8_t)value;
    }
    return dst;
}

void* memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = dst;
    const uint8_t* s = src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

static inline void fence(void) { __asm__ volatile("fence" ::: "memory"); }

static inline uint32_t read_csr_7c0(void) {
    uint32_t value;
    __asm__ volatile("csrr %0, 0x7c0" : "=r"(value));
    return value;
}

// Bit 3 of CSR 0x7C0 turns the L1 data cache off, as tt-metal's set_l1_data_cache<false>() does. With the cache on,
// the core can keep reading a stale copy of a word the host has since rewritten.
static inline void disable_l1_data_cache(void) { __asm__ volatile("fence\n\tcsrs 0x7c0, %0" : : "r"(0x8u) : "memory"); }

static inline uint64_t wall_clock(void) {
    const uint32_t lo = REG32(RISCV_DEBUG_REG_WALL_CLOCK_L);
    const uint32_t hi = REG32(RISCV_DEBUG_REG_WALL_CLOCK_H);
    return ((uint64_t)hi << 32) | lo;
}

// NOC registers, addressed as tt-metal's NOC_CMD_BUF_WRITE_REG / NOC_STATUS_READ_REG / NOC_CFG_READ_REG do.
static inline void cmd_buf_write(uint32_t buf, uint32_t reg, uint32_t value) {
    REG32((buf << NOC_CMD_BUF_OFFSET_BIT) + (NOC << NOC_INSTANCE_OFFSET_BIT) + reg) = value;
}

static inline uint32_t cmd_buf_read(uint32_t buf, uint32_t reg) {
    return REG32((buf << NOC_CMD_BUF_OFFSET_BIT) + (NOC << NOC_INSTANCE_OFFSET_BIT) + reg);
}

static inline int cmd_buf_ready(uint32_t buf) { return cmd_buf_read(buf, NOC_CMD_CTRL) == NOC_CTRL_STATUS_READY; }

static inline uint32_t noc_status(uint32_t id) { return REG32((NOC << NOC_INSTANCE_OFFSET_BIT) + NOC_STATUS(id)); }

static inline uint32_t noc_cfg_read(uint32_t noc, uint32_t id) {
    return REG32((noc << NOC_INSTANCE_OFFSET_BIT) + NOC_CFG(id));
}

static inline void noc_cfg_write(uint32_t noc, uint32_t id, uint32_t value) {
    REG32((noc << NOC_INSTANCE_OFFSET_BIT) + NOC_CFG(id)) = value;
}

// One non-posted NOC write of at most NOC_MAX_BURST_SIZE (16 KiB) from L1, counted against transaction ID tid. The
// packet tag is latched when the request is sent, so it is set for every packet. The caller has checked that the
// command buffer is ready.
static void noc_write_packet(uint32_t src_l1, uint64_t dst, uint32_t coord, uint32_t len, uint32_t tid) {
    cmd_buf_write(WR_CMD_BUF, NOC_PACKET_TAG, NOC_PACKET_TAG_TRANSACTION_ID(tid));
    cmd_buf_write(WR_CMD_BUF, NOC_TARG_ADDR_LO, src_l1);
    cmd_buf_write(WR_CMD_BUF, NOC_RET_ADDR_LO, (uint32_t)dst);
    cmd_buf_write(WR_CMD_BUF, NOC_RET_ADDR_MID, (uint32_t)(dst >> 32) & NOC_PCIE_MASK);
    cmd_buf_write(WR_CMD_BUF, NOC_RET_ADDR_COORDINATE, coord);
    cmd_buf_write(WR_CMD_BUF, NOC_AT_LEN_BE, len);
    cmd_buf_write(WR_CMD_BUF, NOC_CMD_CTRL, NOC_CTRL_SEND_REQ);
}

// NOC reads from (coord, src) into L1, split into packets of at most 16 KiB, all counted against tid.
static void noc_read_tid(uint64_t src, uint32_t coord, uint32_t dst_l1, uint32_t len, uint32_t tid) {
    while (len) {
        const uint32_t n = len < NOC_MAX_BURST_SIZE ? len : NOC_MAX_BURST_SIZE;
        while (!cmd_buf_ready(RD_CMD_BUF)) {
        }
        cmd_buf_write(RD_CMD_BUF, NOC_PACKET_TAG, NOC_PACKET_TAG_TRANSACTION_ID(tid));
        cmd_buf_write(RD_CMD_BUF, NOC_RET_ADDR_LO, dst_l1);
        cmd_buf_write(RD_CMD_BUF, NOC_TARG_ADDR_LO, (uint32_t)src);
        cmd_buf_write(RD_CMD_BUF, NOC_TARG_ADDR_MID, (uint32_t)(src >> 32) & NOC_PCIE_MASK);
        cmd_buf_write(RD_CMD_BUF, NOC_TARG_ADDR_COORDINATE, coord);
        cmd_buf_write(RD_CMD_BUF, NOC_AT_LEN_BE, n);
        cmd_buf_write(RD_CMD_BUF, NOC_CMD_CTRL, NOC_CTRL_SEND_REQ);
        src += n;
        dst_l1 += n;
        len -= n;
    }
}

// GDDR DMA, as tt-metal's experimental/gddr_dma.h dma_async_read / dma_async_write: wait until the engine can take a
// request (a full queue drops it silently), program the addresses, then the attributes start the transfer.
static void dma_read(uint64_t src_gddr, uint32_t dst_l1, uint32_t size) {
    DmaTxqTransferAttrs_u attrs = {.val = DmaTxqTransferAttrs_DEFAULT};
    attrs.f.transfer_size_words = size >> 4;
    attrs.f.transfer_start_read = 1;
    while ((READ_TX_CTRL_REG(TX_CTRL_TX_READ_STATUS_REG_OFFSET) & 1u) != 1u) {
    }
    WRITE_TX_STREAM_REG(DMA_READ_STREAM, TX_REG_STREAM_READ_TRANSFER_SOURCE_LOW_REG_OFFSET, (uint32_t)src_gddr);
    WRITE_TX_STREAM_REG(
        DMA_READ_STREAM, TX_REG_STREAM_READ_TRANSFER_SOURCE_HIGH_REG_OFFSET, (uint32_t)(src_gddr >> 32));
    WRITE_TX_STREAM_REG(DMA_READ_STREAM, TX_REG_STREAM_READ_TRANSFER_DEST_REG_OFFSET, dst_l1);
    WRITE_TX_STREAM_REG(DMA_READ_STREAM, TX_REG_STREAM_TRANSFER_ATTRIBUTES_REG_OFFSET, attrs.val);
}

static void dma_write(uint32_t src_l1, uint64_t dst_gddr, uint32_t size) {
    DmaTxqTransferAttrs_u attrs = {.val = DmaTxqTransferAttrs_DEFAULT};
    attrs.f.transfer_size_words = size >> 4;
    attrs.f.start_of_packet = 0;
    attrs.f.end_of_packet = 0;
    attrs.f.transfer_start_raw = 1;
    while ((READ_TX_CTRL_REG(TX_CTRL_TX_WRITE_STATUS_REG_OFFSET) & 1u) != 1u) {
    }
    WRITE_TX_STREAM_REG(DMA_WRITE_STREAM, TX_REG_STREAM_WRITE_TRANSFER_START_ADDR_REG_OFFSET, src_l1);
    WRITE_TX_STREAM_REG(DMA_WRITE_STREAM, TX_REG_STREAM_WRITE_DEST_ADDR_LOW_REG_OFFSET, (uint32_t)dst_gddr);
    WRITE_TX_STREAM_REG(DMA_WRITE_STREAM, TX_REG_STREAM_WRITE_DEST_ADDR_HIGH_REG_OFFSET, (uint32_t)(dst_gddr >> 32));
    WRITE_TX_STREAM_REG(DMA_WRITE_STREAM, TX_REG_STREAM_TRANSFER_ATTRIBUTES_REG_OFFSET, attrs.val);
}

static inline uint32_t dma_stream_status(uint32_t stream) {
    return READ_TX_STREAM_REG(stream, TX_REG_STREAM_STATUS_REG_OFFSET);
}

static inline uint32_t dma_reads_outstanding(void) {
    const DmaTxqStatus_u s = {.val = dma_stream_status(DMA_READ_STREAM)};
    return s.f.num_reads_outstanding;
}

// The writes start with transfer_start_raw. The status register has a count for writes and one for raw writes;
// taking the larger is right whichever of them the engine bumps (dma_wr_probe in the control block shows which).
static inline uint32_t dma_writes_outstanding(void) {
    const DmaTxqStatus_u s = {.val = dma_stream_status(DMA_WRITE_STREAM)};
    const uint32_t writes = s.f.num_writes_outstanding;
    const uint32_t raw = s.f.num_raw_writes_outstanding;
    return writes > raw ? writes : raw;
}

// One transaction: a slice of the arena and the two legs that move it.
struct txn {
    uint64_t dram;
    uint64_t host;
    uint32_t l1;
    uint32_t len;
    uint32_t charged;  // Arena bytes held: len rounded up to 64, plus any padding skipped at the end of the arena.
    uint32_t cmd;      // Index of the command it belongs to.
    uint32_t op;
    uint32_t last;  // Last transaction of its command.
};

struct state {
    // Arena: a ring of bytes, allocated at tail and freed oldest first, so only the amount in use is needed.
    uint32_t tail;
    uint32_t used;
    // Transactions: counts of those whose first leg was issued, whose second leg was issued, and that are retired;
    // and the slot (= transaction ID) of the next one of each kind.
    uint32_t issued;
    uint32_t moved;
    uint32_t retired;
    uint32_t slot_issue;
    uint32_t slot_move;
    uint32_t slot_retire;
    uint32_t max_txns;
    uint32_t moved_bytes;  // Of the oldest transaction not yet moved (R): bytes already handed to the NOC.
    uint32_t landed;       // Its DMA read was seen to finish.
    uint32_t dma_reads;    // Issued, not yet seen to finish.
    uint32_t dma_writes;   // Issued, not yet retired.
    // Commands.
    uint32_t seen;
    uint32_t done;
    uint32_t status;
    uint32_t err_cmd;
    uint32_t failed;    // Intake stopped by a bad command or configuration.
    uint32_t reported;  // The failure has been published.
    uint32_t probed;
    // The command being cut into transactions.
    uint32_t have;
    uint32_t op;
    uint32_t size;
    uint32_t off;
    uint32_t txn_size;
    uint64_t dram;
    uint64_t host;
    // Configuration, read whenever a command starts with nothing in flight.
    uint64_t host_done;
    uint32_t pcie;
    uint64_t last_ticks;
    // Raw writes (struct drisc_wake).
    uint32_t kicks;  // Kicks served.
    uint32_t raw_sent;
    uint32_t raw_acked;
    uint32_t woken;   // Last ticket served.
    uint32_t raised;  // After a failure: the ticket the wake count was raised to, or 0.
};

static struct txn txns[DRISC_MAX_TXNS];
static uint64_t cmd_start[DRISC_RING_SLOTS];

static inline uint32_t next_slot(const struct state* s, uint32_t slot) {
    return slot + 1 == s->max_txns ? 0 : slot + 1;
}

// Takes len bytes (a multiple of 64, at most half the arena) from the arena, or returns 0 if they are not free yet.
static int arena_alloc(struct state* s, uint32_t len, uint32_t* l1, uint32_t* charged) {
    const uint32_t pad = s->tail + len > DRISC_ARENA_SIZE ? DRISC_ARENA_SIZE - s->tail : 0;
    if (s->used + pad + len > DRISC_ARENA_SIZE) {
        return 0;
    }
    if (pad) {
        s->tail = 0;
    }
    *l1 = DRISC_ARENA_BASE + s->tail;
    *charged = pad + len;
    s->tail += len;
    if (s->tail == DRISC_ARENA_SIZE) {
        s->tail = 0;
    }
    s->used += pad + len;
    return 1;
}

static inline int txn_size_ok(uint32_t size) { return size >= 64 && size % 64 == 0 && size <= DRISC_ARENA_SIZE / 2; }

static void fail(struct state* s, uint32_t status) {
    s->failed = 1;
    s->status = status;
    s->err_cmd = s->seen;
}

// Writes struct drisc_done to host memory. Callers make sure everything it reports has finished first: the PCIe tile
// does not keep the order of writes on their way to host memory.
static void publish(struct state* s) {
    // The staged record's previous write must have left L1 before the stage is rewritten.
    while (noc_status(NIU_MST_WRITE_REQS_OUTGOING_ID(DRISC_DONE_TID)) != 0) {
    }
    volatile struct drisc_done* d = (volatile struct drisc_done*)DRISC_DONE_STAGE;
    const uint64_t now = wall_clock();
    d->magic = DRISC_MAGIC_ALIVE;
    d->done = s->done;
    d->status = s->status;
    d->wake = s->raised ? s->raised : s->done;
    d->err_cmd = s->err_cmd;
    d->ticks_lo = (uint32_t)s->last_ticks;
    d->ticks_hi = (uint32_t)(s->last_ticks >> 32);
    d->wall_lo = (uint32_t)now;
    d->wall_hi = (uint32_t)(now >> 32);
    fence();  // The record must be in L1 before the NOC reads it.
    while (!cmd_buf_ready(WR_CMD_BUF)) {
    }
    noc_write_packet(DRISC_DONE_STAGE, s->host_done, s->pcie, sizeof(struct drisc_done), DRISC_DONE_TID);
}

// Starts the next command from the ring if one is there. Returns 0 if there is none yet.
static int take_command(volatile struct drisc_ctrl* c, struct state* s) {
    if (c->doorbell == s->seen) {
        return 0;
    }
    fence();  // Read the slot only after seeing the doorbell.
    const volatile struct drisc_cmd* cmd =
        (const volatile struct drisc_cmd*)(DRISC_RING_BASE +
                                           (s->seen & (DRISC_RING_SLOTS - 1)) * sizeof(struct drisc_cmd));
    if (cmd->seq != s->seen) {
        return 0;  // The doorbell overtook the slot's contents; look again on the next pass.
    }
    if (s->issued == s->retired) {
        // Nothing in flight: take the configuration, which may have changed since the last idle point.
        const uint32_t max_txns = c->max_txns;
        if (max_txns < 1 || max_txns > DRISC_MAX_TXNS || !txn_size_ok(c->txn_size_d2h) ||
            !txn_size_ok(c->txn_size_h2d)) {
            fail(s, DRISC_ERR_CONFIG);
            return 0;
        }
        s->max_txns = max_txns;
        s->slot_issue = s->slot_move = s->slot_retire = 0;
        s->host_done = ((uint64_t)c->host_done_hi << 32) | c->host_done_lo;
        s->pcie = c->pcie_xy & 0xFFFu;
    }
    s->op = cmd->op;
    s->size = cmd->size;
    s->dram = ((uint64_t)cmd->dram_hi << 32) | cmd->dram_lo;
    s->host = ((uint64_t)cmd->host_hi << 32) | cmd->host_lo;
    if (s->op != DRISC_OP_D2H && s->op != DRISC_OP_H2D) {
        fail(s, DRISC_ERR_OP);
        return 0;
    }
    if (s->size == 0 || s->size % 64 || s->dram % 64 || s->host % 64) {
        fail(s, DRISC_ERR_ARGS);
        return 0;
    }
    s->txn_size = s->op == DRISC_OP_D2H ? c->txn_size_d2h : c->txn_size_h2d;
    if (!txn_size_ok(s->txn_size)) {
        fail(s, DRISC_ERR_CONFIG);
        return 0;
    }
    cmd_start[s->seen & (DRISC_RING_SLOTS - 1)] = wall_clock();
    s->off = 0;
    s->have = 1;
    return 1;
}

// 1. Cut commands into transactions and issue their first leg, while transaction IDs and arena space last.
static void intake(volatile struct drisc_ctrl* c, struct state* s) {
    while (!s->failed) {
        if (!s->have && !take_command(c, s)) {
            return;
        }
        if (s->issued - s->retired == s->max_txns) {
            return;
        }
        const uint32_t rest = s->size - s->off;
        const uint32_t len = rest < s->txn_size ? rest : s->txn_size;
        uint32_t l1;
        uint32_t charged;
        if (!arena_alloc(s, len, &l1, &charged)) {
            return;
        }
        struct txn* t = &txns[s->slot_issue];
        t->dram = s->dram + s->off;
        t->host = s->host + s->off;
        t->l1 = l1;
        t->len = len;
        t->charged = charged;
        t->cmd = s->seen;
        t->op = s->op;
        t->last = len == rest;
        if (t->op == DRISC_OP_D2H) {
            dma_read(t->dram, l1, len);
            s->dma_reads++;
        } else {
            noc_read_tid(t->host, s->pcie, l1, len, s->slot_issue);
        }
        s->slot_issue = next_slot(s, s->slot_issue);
        s->issued++;
        s->off += len;
        if (t->last) {
            s->have = 0;
            s->seen++;
        }
    }
}

// 2. Retire the oldest transactions whose second leg has finished. Returns 1 if a command completed.
static int retire(struct state* s) {
    uint32_t newest = 0;
    int completed = 0;
    while (s->retired != s->moved) {
        const struct txn* t = &txns[s->slot_retire];
        if (t->op == DRISC_OP_D2H) {
            if (noc_status(NIU_MST_REQS_OUTSTANDING_ID(s->slot_retire)) != 0) {
                break;  // Writes to the host not all acknowledged yet.
            }
        } else {
            if (dma_writes_outstanding() >= s->dma_writes) {
                break;  // Its DMA write, the oldest on the stream, has not finished.
            }
            s->dma_writes--;
        }
        s->used -= t->charged;
        if (t->last) {
            s->done++;
            newest = t->cmd;
            completed = 1;
        }
        s->slot_retire = next_slot(s, s->slot_retire);
        s->retired++;
    }
    if (completed) {
        s->last_ticks = wall_clock() - cmd_start[newest & (DRISC_RING_SLOTS - 1)];
    }
    return completed;
}

// 3. Issue the second leg of the oldest transactions whose first leg has landed. R writes go out packet by packet,
// only while the write command buffer is free, so the loop never waits on it.
static void move(volatile struct drisc_ctrl* c, struct state* s) {
    while (s->moved != s->issued) {
        const struct txn* t = &txns[s->slot_move];
        if (t->op == DRISC_OP_D2H) {
            if (!s->landed) {
                if (dma_reads_outstanding() >= s->dma_reads) {
                    return;  // Its DMA read, the oldest on the stream, has not finished.
                }
                s->dma_reads--;
                s->landed = 1;
            }
            while (s->moved_bytes < t->len && cmd_buf_ready(WR_CMD_BUF)) {
                const uint32_t rest = t->len - s->moved_bytes;
                const uint32_t n = rest < NOC_MAX_BURST_SIZE ? rest : NOC_MAX_BURST_SIZE;
                noc_write_packet(t->l1 + s->moved_bytes, t->host + s->moved_bytes, s->pcie, n, s->slot_move);
                s->moved_bytes += n;
            }
            if (s->moved_bytes < t->len) {
                return;
            }
        } else {
            // A ready read command buffer means its last request has reached the NIU and is being counted.
            if (!cmd_buf_ready(RD_CMD_BUF) || noc_status(NIU_MST_REQS_OUTSTANDING_ID(s->slot_move)) != 0) {
                return;  // Read responses from the host not all in yet.
            }
            dma_write(t->l1, t->dram, t->len);
            s->dma_writes++;
            if (!s->probed) {
                c->dma_wr_probe = dma_stream_status(DMA_WRITE_STREAM);
                s->probed = 1;
            }
        }
        s->moved_bytes = 0;
        s->landed = 0;
        s->slot_move = next_slot(s, s->slot_move);
        s->moved++;
    }
}

// Raw writes (struct drisc_wake) run only after a done record and with the heartbeat, never on the other loop passes.
// Even a check of local state on every pass cost R 2.4-3% and W 1-1.6% at 1 GiB, likely because this loop issues each
// write packet as soon as the command buffer frees, so every extra instruction delays packets. Raw writes are rare, so
// these functions may wait.

// One raw write. The previous one must be acknowledged first: that frees its stage word. The value sits in L1 at the
// destination's offset modulo 16, as tt-metal's emulated inline write on Blackhole places it
// (noc_get_interim_inline_value_addr).
static void raw_send(volatile struct drisc_ctrl* c, struct state* s, volatile struct drisc_wake* w) {
    while (noc_status(NIU_MST_REQS_OUTSTANDING_ID(DRISC_RAW_TID)) != 0) {
    }
    const uint64_t addr = ((uint64_t)w->addr_hi << 32) | w->addr_lo;
    const uint32_t stage = DRISC_RAW_STAGE + ((uint32_t)addr & 0xFu);
    REG32(stage) = w->data;
    fence();  // The value must be in L1 before the NOC reads it.
    while (!cmd_buf_ready(WR_CMD_BUF)) {
    }
    noc_write_packet(stage, addr, c->pcie_xy & 0xFFFu, 4, DRISC_RAW_TID);
    s->raw_sent++;
    w->sent = s->raw_sent;
}

// Serves a ticket that is done. Right after a done record this catches the ticket the record has just reached, with
// no delay; with the heartbeat, a ticket armed when already done (the host's recheck sees it done and does not sleep,
// so that MSI is not waited for). The done record reporting the ticket is acknowledged first, so the host can see it
// before the interrupt.
//
// Once a failure has been reported, a ticket not yet done never will be. Then the wake count in the done record is
// raised to the ticket and the record written again before the raw write, so that a host sleeping on the ticket wakes
// and sees the failure instead of waiting out its timeout.
static void raw_wake(volatile struct drisc_ctrl* c, struct state* s) {
    volatile struct drisc_wake* w = (volatile struct drisc_wake*)DRISC_WAKE_BASE;
    const uint32_t wake = w->wake;
    if (wake == 0 || wake == s->woken) {
        return;
    }
    if ((int32_t)(s->done - wake) < 0) {
        if (!s->reported) {
            return;
        }
        s->raised = wake;
        publish(s);
    }
    while (noc_status(NIU_MST_REQS_OUTSTANDING_ID(DRISC_DONE_TID)) != 0) {
    }
    raw_send(c, s, w);
    s->woken = wake;
    w->woken = wake;
    w->wake_done = s->done;
}

// With the heartbeat: kicks, and the ack count the host waits on.
static void raw_heartbeat(volatile struct drisc_ctrl* c, struct state* s) {
    volatile struct drisc_wake* w = (volatile struct drisc_wake*)DRISC_WAKE_BASE;
    raw_wake(c, s);
    if (w->kick != s->kicks) {
        raw_send(c, s, w);
        s->kicks++;
    }
    if (s->raw_acked != s->raw_sent && noc_status(NIU_MST_REQS_OUTSTANDING_ID(DRISC_RAW_TID)) == 0) {
        s->raw_acked = s->raw_sent;
        w->acked = s->raw_acked;
    }
}

static void snapshot(volatile struct drisc_ctrl* c, const struct state* s, uint32_t loops) {
    const uint64_t now = wall_clock();
    c->wall_lo = (uint32_t)now;
    c->wall_hi = (uint32_t)(now >> 32);
    c->heartbeat = c->heartbeat + 1;
    c->cmds_seen = s->seen;
    c->cmds_done = s->done;
    c->status = s->status;
    c->err_cmd = s->err_cmd;
    c->txn_issued = s->issued;
    c->txn_moved = s->moved;
    c->txn_retired = s->retired;
    c->dma_reads = s->dma_reads;
    c->dma_writes = s->dma_writes;
    c->arena_used = s->used;
    c->niu_wr_ack = noc_status(NIU_MST_WR_ACK_RECEIVED);
    c->niu_wr_sent = noc_status(NIU_MST_NONPOSTED_WR_REQ_SENT);
    c->niu_rd_resp = noc_status(NIU_MST_RD_RESP_RECEIVED);
    c->dma_status[0] = dma_stream_status(0);
    c->dma_status[1] = dma_stream_status(1);
    c->loops = loops;
}

static void serve(volatile struct drisc_ctrl* c) {
    struct state s;
    memset(&s, 0, sizeof(s));
    for (uint32_t loops = 1;; loops++) {
        if ((loops & POLL_MASK) == 0) {
            snapshot(c, &s, loops);
            raw_heartbeat(c, &s);
            if (c->stop && !s.have && s.issued == s.retired && (s.failed || s.seen == c->doorbell)) {
                return;
            }
        }
        intake(c, &s);
        if (retire(&s)) {
            publish(&s);
            raw_wake(c, &s);
        }
        move(c, &s);
        if (s.failed && !s.reported && !s.have && s.issued == s.retired) {
            publish(&s);  // Everything before the bad command has finished; now report it.
            s.reported = 1;
            raw_wake(c, &s);
        }
    }
}

// NOC0 command buffers, as tt-metal's noc_init_one() sets them up: writes take their source from this tile's L1,
// read responses return to it. The coordinate is NOC_ID_LOGICAL, the one other tiles address this NIU by.
static uint32_t noc_setup(void) {
    const uint32_t self = noc_cfg_read(NOC, NOC_ID_LOGICAL) & 0xFFFu;
    cmd_buf_write(
        WR_CMD_BUF,
        NOC_CTRL,
        NOC_CMD_CPY | NOC_CMD_WR | NOC_CMD_VC_STATIC | NOC_CMD_STATIC_VC(NOC_VC) | NOC_CMD_RESP_MARKED);
    cmd_buf_write(WR_CMD_BUF, NOC_TARG_ADDR_MID, 0);
    cmd_buf_write(WR_CMD_BUF, NOC_TARG_ADDR_COORDINATE, self);
    cmd_buf_write(
        RD_CMD_BUF,
        NOC_CTRL,
        NOC_CMD_CPY | NOC_CMD_RD | NOC_CMD_RESP_MARKED | NOC_CMD_VC_STATIC | NOC_CMD_STATIC_VC(NOC_VC));
    cmd_buf_write(RD_CMD_BUF, NOC_RET_ADDR_MID, 0);
    cmd_buf_write(RD_CMD_BUF, NOC_RET_ADDR_COORDINATE, self);
    for (uint32_t buf = 0; buf < 4; buf++) {
        cmd_buf_write(buf, NOC_PACKET_TAG, 0);
    }
    return self;
}

int main(void) {
    volatile struct drisc_ctrl* const c = (volatile struct drisc_ctrl*)DRISC_CTRL_BASE;

    // First, so the host can tell "never started" from "stuck in start-up".
    c->magic = DRISC_MAGIC_BOOT;

    const uint32_t csr_entry = read_csr_7c0();
    disable_l1_data_cache();
    c->abi = DRISC_ABI_VERSION;
    c->csr_7c0_entry = csr_entry;
    c->csr_7c0_run = read_csr_7c0();
    for (uint32_t noc = 0; noc < 2; noc++) {
        c->noc_node_id[noc] = REG32((noc << NOC_INSTANCE_OFFSET_BIT) + NOC_NODE_ID);
        c->niu_cfg_0_boot[noc] = noc_cfg_read(noc, NIU_CFG_0);
    }

    // Stream mode on NIU0 only: what tt-metal's drisc_init_niu_modes() does when only NIU1 stays in NOC2AXI.
    noc_cfg_write(0, NIU_CFG_0, c->niu_cfg_0_boot[0] & ~(1u << NIU_CFG_0_AXI_SUBORDINATE_ENABLE));
    for (uint32_t noc = 0; noc < 2; noc++) {
        c->niu_cfg_0_run[noc] = noc_cfg_read(noc, NIU_CFG_0);
    }
    c->noc_id_logical = noc_setup();

    // Longest GDDR DMA bursts, as tt-metal's DRISC DMA bandwidth test sets them (dma_set_burst_size(255)). The
    // engine's state outlives a program, so also wait out anything a previous one left in flight.
    DmaCtrlTransferAttrs_u dma_attrs = {.val = READ_TX_CTRL_REG(TX_CTRL_TX_TRANSFER_ATTRIBUTES_REG_OFFSET)};
    dma_attrs.f.max_burst_size = 255;
    WRITE_TX_CTRL_REG(TX_CTRL_TX_TRANSFER_ATTRIBUTES_REG_OFFSET, dma_attrs.val);
    c->dma_attrs = READ_TX_CTRL_REG(TX_CTRL_TX_TRANSFER_ATTRIBUTES_REG_OFFSET);
    for (uint32_t stream = 0; stream < 2; stream++) {
        while (dma_stream_status(stream) & (DmaTxqStatus_READ_MASK | DmaTxqStatus_WRITE_MASK)) {
        }
    }

    // The loop refreshes the wall clock only every 256 passes; the host may read it as soon as it sees ALIVE.
    const uint64_t now = wall_clock();
    c->wall_lo = (uint32_t)now;
    c->wall_hi = (uint32_t)(now >> 32);
    c->magic = DRISC_MAGIC_ALIVE;
    serve(c);

    // Stop: put NIU0 back in NOC2AXI mode and the DMA attributes back to their defaults, so the tile is as Metal and
    // UMD expect it, then park. serve() returns only with every transaction retired; the last done record may still
    // be on its way, and the NIU must not change mode under it. So may a raw write.
    while (noc_status(NIU_MST_REQS_OUTSTANDING_ID(DRISC_DONE_TID)) != 0 ||
           noc_status(NIU_MST_REQS_OUTSTANDING_ID(DRISC_RAW_TID)) != 0) {
    }
    WRITE_TX_CTRL_REG(TX_CTRL_TX_TRANSFER_ATTRIBUTES_REG_OFFSET, DmaCtrlTransferAttrs_DEFAULT);
    noc_cfg_write(0, NIU_CFG_0, noc_cfg_read(0, NIU_CFG_0) | (1u << NIU_CFG_0_AXI_SUBORDINATE_ENABLE));
    c->niu_cfg_0_run[0] = noc_cfg_read(0, NIU_CFG_0);
    c->dma_attrs = READ_TX_CTRL_REG(TX_CTRL_TX_TRANSFER_ATTRIBUTES_REG_OFFSET);
    fence();
    c->magic = DRISC_MAGIC_STOPPED;
    for (;;) {
    }
}
