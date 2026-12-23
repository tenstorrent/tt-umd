// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <fmt/base.h>
#include <gtest/gtest.h>

#if defined(__x86_64__)
#include <cpuid.h>
#endif
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "common/microbenchmark_utils.hpp"
#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"

using namespace tt;
using namespace tt::umd;
using namespace tt::umd::test::utils;

#if defined(__x86_64__)

namespace {

constexpr size_t TLB_SIZE = 2 * ONE_MIB;
constexpr uint32_t LINE = 64;
constexpr uint32_t SWEEP_END = 0x800;
constexpr int WARMUP = 128;
constexpr int TIMED = 512;

volatile uint64_t sink;

double now_ns() {
    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void sfence() { asm volatile("sfence" ::: "memory"); }

// Mean ns per call of fn(), after a warm-up.
template <typename F>
double time_ns(F&& fn) {
    for (int i = 0; i < WARMUP; i++) {
        fn();
    }
    const double t0 = now_ns();
    for (int i = 0; i < TIMED; i++) {
        fn();
    }
    return (now_ns() - t0) / TIMED;
}

void op_none() {}

void op_steady_clock() { sink = std::chrono::steady_clock::now().time_since_epoch().count(); }

void op_rdtscp() {
    uint32_t lo, hi, aux;
    asm volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux));
    sink = lo;
}

void op_rdtsc() {
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    sink = lo;
}

void op_lfence_rdtsc() {
    uint32_t lo, hi;
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi));
    sink = lo;
}

void op_rdpid() {
    uint64_t id;
    asm volatile("rdpid %0" : "=r"(id));
    sink = id;
}

void op_rdrand() {
    uint64_t r;
    asm volatile("rdrand %0" : "=r"(r) : : "cc");
    sink = r;
}

void op_lfence() { asm volatile("lfence" ::: "memory"); }

void op_mfence() { asm volatile("mfence" ::: "memory"); }

void op_syscall() { sink = static_cast<uint64_t>(syscall(SYS_getpid)); }

// Sixteen 4 B stores covering one 64 B line, with op() before each store.
template <void (*op)()>
void store_line(volatile uint32_t* line, uint32_t value) {
    for (int i = 0; i < 16; i++) {
        op();
        line[i] = value;
    }
    sfence();
}

bool cpu_has_rdrand() {
    uint32_t a, b, c, d;
    return __get_cpuid(1, &a, &b, &c, &d) != 0 && (c & (1u << 30)) != 0;
}

bool cpu_has_rdpid() {
    uint32_t a, b, c, d;
    return __get_cpuid_count(7, 0, &a, &b, &c, &d) != 0 && (c & (1u << 22)) != 0;
}

struct StoreVariant {
    const char* name;
    void (*store)(volatile uint32_t*, uint32_t);
};

// Lines whose time is more than twice the median of their column.
std::string slow_lines(const std::vector<double>& ns) {
    std::vector<double> sorted = ns;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    std::string lines;
    for (size_t i = 0; i < ns.size(); i++) {
        if (ns[i] > 2 * median) {
            lines += fmt::format("{}0x{:03x}", lines.empty() ? "" : " ", i * LINE);
        }
    }
    return lines.empty() ? "none" : lines;
}

}  // namespace

// Host write cost of each 64 B line in the first 2 KB of a Tensix L1, through a 2 MB write-combined
// TLB window, with one instruction executed before each of the line's sixteen 4 B stores. With a
// clock read between the stores, some lines (on the hosts tested: 0x0, 0x80, 0x100, 0x140, 0x1C0,
// 0x280, 0x2C0, 0x3C0) are no longer write-combined and cost one PCIe write per store.
// Overwrites L1 0x0-0x7FF of the first Tensix core of chip 0.
TEST(MicrobenchmarkWcCombining, InstructionBetweenStores) {
    std::unique_ptr<Cluster> cluster = std::make_unique<Cluster>();
    if (cluster->get_cluster_description()->get_arch() != ARCH::BLACKHOLE) {
        GTEST_SKIP() << "Blackhole only: needs a 2 MB TLB whose offsets equal the device address bits.";
    }
    const SocDescriptor& soc = cluster->get_soc_descriptor(CHIP_ID);
    const CoreCoord core = soc.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];
    const ChipId pci_device_number = cluster->get_cluster_description()->get_chips_with_mmio().at(CHIP_ID);
    const std::string chardev = fmt::format("/dev/tenstorrent/{}", pci_device_number);

    tt_device_t* dev = nullptr;
    ASSERT_EQ(tt_device_open(chardev.c_str(), &dev, 0), 0) << chardev;
    ASSERT_EQ(tt_device_set_power_state(dev, TT_POWER_FLAG_TENSIX_ENABLE, 4), 0);
    tt_tlb_t* tlb = nullptr;
    ASSERT_EQ(tt_tlb_alloc(dev, TLB_SIZE, TT_MMIO_CACHE_MODE_WC, &tlb), 0);
    ASSERT_EQ(tt_tlb_map_unicast(dev, tlb, static_cast<uint8_t>(core.x), static_cast<uint8_t>(core.y), 0), 0);
    void* mmio = nullptr;
    ASSERT_EQ(tt_tlb_get_mmio(tlb, &mmio), 0);
    auto* base = static_cast<volatile uint8_t*>(mmio);

    std::vector<StoreVariant> variants = {
        {"none", store_line<op_none>},
        {"steady_clock::now", store_line<op_steady_clock>},
        {"rdtscp", store_line<op_rdtscp>},
        {"rdtsc", store_line<op_rdtsc>},
        {"lfence;rdtsc", store_line<op_lfence_rdtsc>},
        {"lfence", store_line<op_lfence>},
        {"mfence", store_line<op_mfence>},
        {"syscall(getpid)", store_line<op_syscall>},
    };
    if (cpu_has_rdpid()) {
        variants.push_back({"rdpid", store_line<op_rdpid>});
    }
    if (cpu_has_rdrand()) {
        variants.push_back({"rdrand", store_line<op_rdrand>});
    }

    fmt::print("ns per 64 B line, chip {} ({}), core ({}, {})\n", CHIP_ID, chardev, core.x, core.y);
    fmt::print("{:>6}", "line");
    for (const StoreVariant& variant : variants) {
        fmt::print(" {:>18}", variant.name);
    }
    fmt::print("\n");

    std::vector<std::vector<double>> ns(variants.size());
    uint32_t value = 0x10000;
    for (uint32_t offset = 0; offset < SWEEP_END; offset += LINE) {
        auto* line = reinterpret_cast<volatile uint32_t*>(base + offset);
        fmt::print("0x{:03x} ", offset);
        for (size_t v = 0; v < variants.size(); v++) {
            ns[v].push_back(time_ns([&] { variants[v].store(line, ++value); }));
            fmt::print(" {:>18.0f}", ns[v].back());
            for (int w = 0; w < 16; w++) {
                EXPECT_EQ(line[w], value) << variants[v].name << " line 0x" << std::hex << offset << " word " << w;
            }
        }
        fmt::print("\n");
    }
    fmt::print("\nLines over 2x their column's median:\n");
    for (size_t v = 0; v < variants.size(); v++) {
        fmt::print("{:>18}: {}\n", variants[v].name, slow_lines(ns[v]));
    }

    EXPECT_EQ(tt_tlb_free(dev, tlb), 0);
    EXPECT_EQ(tt_device_close(dev), 0);
}

// The same effect through UMD's own write paths: write_aligned (one 4 B store per word) and
// write_block, to an affected line (0x80) and a normal one (0x40), on a write-combined IoWindow.
TEST(MicrobenchmarkWcCombining, UmdWritePaths) {
    std::unique_ptr<Cluster> cluster = std::make_unique<Cluster>();
    if (cluster->get_cluster_description()->get_arch() != ARCH::BLACKHOLE) {
        GTEST_SKIP() << "Blackhole only: needs a 2 MB TLB whose offsets equal the device address bits.";
    }
    const CoreCoord core = cluster->get_soc_descriptor(CHIP_ID).get_cores(CoreType::TENSIX)[0];
    std::unique_ptr<IoWindow> window =
        cluster->create_io_window(CHIP_ID, core, 0, {.mapping = HostMemoryCaching::WC, .size = SWEEP_END});
    ASSERT_NE(window, nullptr);

    std::vector<uint8_t> data(64, 0x5a);
    fmt::print("{:>14} {:>6} {:>14} {:>14}\n", "path", "bytes", "0x40 (ns)", "0x80 (ns)");
    for (size_t size : {16, 64}) {
        const double aligned_normal = time_ns([&] {
            window->write_aligned(0x40, data.data(), size);
            sfence();
        });
        const double aligned_slow = time_ns([&] {
            window->write_aligned(0x80, data.data(), size);
            sfence();
        });
        const double block_normal = time_ns([&] {
            window->write_block(0x40, data.data(), size);
            sfence();
        });
        const double block_slow = time_ns([&] {
            window->write_block(0x80, data.data(), size);
            sfence();
        });
        fmt::print("{:>14} {:>6} {:>14.0f} {:>14.0f}\n", "write_aligned", size, aligned_normal, aligned_slow);
        fmt::print("{:>14} {:>6} {:>14.0f} {:>14.0f}\n", "write_block", size, block_normal, block_slow);
    }
}

#endif  // defined(__x86_64__)
