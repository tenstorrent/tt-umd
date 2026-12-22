// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Reset entry. The host writes the address of _start (0x100) to the DRISC reset PC, 0xFFB1_4000, then releases the
// BRISC soft-reset bit. Same shape as tt-metal's tt_metal/hw/toolchain/tmu-crt0.S, without argv.

    .section .start, "ax", @progbits
    .global _start
    .type _start, @function
_start:
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
    la      sp, __stack_top
    call    main
1:  j       1b
    .size _start, . - _start
