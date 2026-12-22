/* SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Code and data go to DRISC L1 0x100-0x1FFF (layout.h). The stack is at the top of the 8 KiB private RAM at
 * 0xFFB0_0000, as in tt-metal's tt_metal/hw/toolchain/main.ld; nothing is loaded there.
 */

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    L1 (rwx)   : ORIGIN = 0x00000100, LENGTH = 0x00001F00
    LOCAL (rw) : ORIGIN = 0xFFB00000, LENGTH = 0x00002000
}

SECTIONS
{
    .text : { KEEP(*(.start)) *(.text .text.*) } > L1
    .rodata : { *(.rodata .rodata.* .srodata .srodata.*) } > L1
    .data : { *(.data .data.* .sdata .sdata.*) } > L1
    PROVIDE(__global_pointer$ = ADDR(.data) + 0x800);
    /* The host zeroes all of L1 before loading, so .bss needs no clearing. */
    .bss (NOLOAD) : { *(.sbss .sbss.* .bss .bss.* COMMON) } > L1

    __stack_top = ORIGIN(LOCAL) + LENGTH(LOCAL);

    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
