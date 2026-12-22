# SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
#
# SPDX-License-Identifier: Apache-2.0
#
# Builds the DRISC data mover program, drisc_pipe.elf, with tt-metal's SFPI toolchain (RV32, -mcpu=tt-bh as tt-metal
# uses for DRISC). Only register headers come from tt-metal: noc/noc_parameters.h and gddr_dma_regs.h, known to work
# at tt-metal 0de8c7f3aad.
#   make TT_METAL=/path/to/tt-metal              # TT_METAL defaults to $TT_METAL_HOME
#   make TT_METAL=... SFPI=/opt/tenstorrent/sfpi # SFPI defaults to tt-metal's runtime/sfpi, else /opt/tenstorrent/sfpi

TT_METAL    ?= $(TT_METAL_HOME)
# The same search order as tt-metal's jit_build.
SFPI        ?= $(firstword $(wildcard $(TT_METAL)/runtime/sfpi) /opt/tenstorrent/sfpi)
BH_INC      := $(TT_METAL)/tt_metal/hw/inc/internal/tt-1xx/blackhole
CC          := $(SFPI)/compiler/bin/riscv-tt-elf-gcc
OBJDUMP     := $(SFPI)/compiler/bin/riscv-tt-elf-objdump
SIZE        := $(SFPI)/compiler/bin/riscv-tt-elf-size

# -fno-tree-loop-distribute-patterns keeps GCC from turning copy loops into memcpy calls, as tt-metal does for
# non-compute cores; there is no libc to link against. --param=min-pagesize=0 tells GCC that pointers into the first
# 4 KiB are valid (L1 starts at address 0), as tt-metal's jit_build/build.cpp does.
CFLAGS      := -mcpu=tt-bh -Os -std=c11 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
               --param=min-pagesize=0 -Wall -Wextra -Werror -I$(BH_INC)
LDFLAGS     := -nostdlib -nostartfiles -T link.ld -Wl,--build-id=none \
               -Wl,-z,max-page-size=16 -Wl,-z,common-page-size=16 -Wl,-Map=drisc_pipe.map

all: drisc_pipe.elf drisc_pipe.lst

drisc_pipe.elf: start.S main.c layout.h link.ld
	$(if $(TT_METAL),,$(error Set TT_METAL or TT_METAL_HOME to a tt-metal checkout, for its register headers))
	$(CC) $(CFLAGS) $(LDFLAGS) start.S main.c -o $@
	$(SIZE) $@

drisc_pipe.lst: drisc_pipe.elf
	$(OBJDUMP) -d $< > $@

clean:
	rm -f drisc_pipe.elf drisc_pipe.lst drisc_pipe.map

.PHONY: all clean
