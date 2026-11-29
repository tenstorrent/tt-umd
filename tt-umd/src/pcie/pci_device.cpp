// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/pcie/pci_device.hpp"

#include <fcntl.h>  // for ::open
#include <fmt/format.h>
#include <sys/mman.h>     // for mmap, munmap
#include <sys/utsname.h>  // for uname
#include <unistd.h>       // for ::close

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>  // for memcpy
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tt-logger/tt-logger.hpp>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include "pcie/power_state.hpp"
#include "tt-kmd-lib/pci_ids.h"
#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd-utils/internal/polling.hpp"
#include "tt-umd-utils/internal/string_utils.hpp"
#include "tt-umd-utils/internal/tracy.hpp"
#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/pcie/silicon_tlb_handle.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"

namespace tt::umd {

template <typename T>
static std::optional<T> try_read_sysfs(const PciDeviceInfo &device_info, const std::string &attribute_name) {
    const auto sysfs_path = fmt::format(
        "/sys/bus/pci/devices/{:04x}:{:02x}:{:02x}.{:x}/{}",
        device_info.pci_domain,
        device_info.pci_bus,
        device_info.pci_device,
        device_info.pci_function,
        attribute_name);
    std::ifstream attribute_file(sysfs_path);
    std::string value_str;
    // operator>> reads single-byte types as characters, so those are parsed as numbers and range-checked.
    using ParsedT = std::conditional_t<sizeof(T) == 1, unsigned int, T>;
    ParsedT value;

    if (!attribute_file.is_open() || !std::getline(attribute_file, value_str)) {
        return std::nullopt;
    }

    std::istringstream iss(value_str);

    // Handle hexadecimal input for integer types.
    if constexpr (std::is_integral_v<T>) {
        if (value_str.substr(0, 2) == "0x") {
            iss >> std::hex;
        }
    }

    if (!(iss >> value)) {
        return std::nullopt;
    }

    if constexpr (sizeof(T) == 1) {
        if (value > std::numeric_limits<T>::max()) {
            return std::nullopt;
        }
    }

    return static_cast<T>(value);
}

template <typename T>
static T read_sysfs(const PciDeviceInfo &device_info, const std::string &attribute_name) {
    auto result = try_read_sysfs<T>(device_info, attribute_name);
    if (!result) {
        const auto sysfs_path = fmt::format(
            "/sys/bus/pci/devices/{:04x}:{:02x}:{:02x}.{:x}/{}",
            device_info.pci_domain,
            device_info.pci_bus,
            device_info.pci_device,
            device_info.pci_function,
            attribute_name);
        UMD_THROW(error::RuntimeError, fmt::format("Failed reading or parsing sysfs attribute: {}", sysfs_path));
    }
    return *result;
}

template <typename T>
T read_sysfs(const PciDeviceInfo &device_info, const std::string &attribute_name, const T &default_value) {
    auto result = try_read_sysfs<T>(device_info, attribute_name);
    return result.value_or(default_value);
}

bool PCIDevice::detect_iommu(const PciDeviceInfo &device_info) {
    auto iommu_type = try_read_sysfs<std::string>(device_info, "iommu_group/type");
    if (iommu_type) {
        return iommu_type->substr(0, 3) == "DMA";  // DMA or DMA-FQ
    }
    return false;
}

// Read on each call rather than cached, since the link can retrain to a different width.
std::optional<uint32_t> PciDeviceInfo::get_current_link_width() const {
    return try_read_sysfs<uint32_t>(*this, "current_link_width");
}

static std::optional<uint8_t> try_read_config_byte(const PciDeviceInfo &device_info, size_t offset) {
    const auto config_path = fmt::format("/sys/bus/pci/devices/{}/config", device_info.pci_bdf);

    std::ifstream config_file(config_path, std::ios::binary);
    if (!config_file.is_open()) {
        return std::nullopt;
    }

    config_file.seekg(offset);
    uint8_t byte;
    if (!config_file.read(reinterpret_cast<char *>(&byte), 1)) {
        return std::nullopt;
    }

    return byte;
}

static std::string get_pci_bdf(
    const uint16_t pci_domain, const uint16_t pci_bus, const uint16_t pci_device, const uint16_t pci_function) {
    return fmt::format("{:04x}:{:02x}:{:02x}.{:x}", pci_domain, pci_bus, pci_device, pci_function);
}

static std::optional<int> get_physical_slot_for_pcie_bdf(const std::string &target_bdf) {
    std::string base_path = "/sys/bus/pci/slots";

    for (const auto &entry : std::filesystem::directory_iterator(base_path)) {
        if (!entry.is_directory()) {
            continue;
        }

        std::string dir_name = entry.path().filename().string();
        if (!tt::umd::utils::is_integer_string(dir_name)) {
            continue;
        }

        int slot_number = std::stoi(dir_name);
        std::string address_file_path = entry.path().string() + "/address";

        if (!std::filesystem::exists(address_file_path)) {
            continue;
        }

        std::ifstream address_file(address_file_path);
        if (!address_file.is_open()) {
            continue;
        }

        std::string bdf;
        if (!std::getline(address_file, bdf)) {
            continue;
        }

        bdf.erase(bdf.find_last_not_of(" \n\r\t") + 1);

        // Append the pci_function 0, as our PCI devices are single function.
        bdf += ".0";

        if (bdf == target_bdf) {
            return slot_number;
        }
    }

    return std::nullopt;
}

PciDeviceInfo PCIDevice::read_device_info(const std::string &device_path) {
    tt_device_t *dev_handle = nullptr;
    int err = tt_device_open(device_path.c_str(), &dev_handle, O_APPEND);
    if (err != 0) {
        UMD_THROW(error::RuntimeError, fmt::format("Failed to open device {}: {}", device_path, strerror(-err)));
    }

    tt_device_attrs_t attrs{};
    err = tt_device_get_attrs(dev_handle, &attrs);
    tt_device_close(dev_handle);
    if (err != 0) {
        UMD_THROW(
            error::RuntimeError, fmt::format("Failed to read device info for {}: {}", device_path, strerror(-err)));
    }

    uint16_t bus = static_cast<uint16_t>(attrs.pci_bus);
    uint16_t dev = static_cast<uint16_t>(attrs.pci_device);
    uint16_t fn = static_cast<uint16_t>(attrs.pci_function);

    std::string pci_bdf = get_pci_bdf(static_cast<uint16_t>(attrs.pci_domain), bus, dev, fn);

    PciDeviceInfo device_info{
        static_cast<uint16_t>(attrs.pci_vendor_id),
        static_cast<uint16_t>(attrs.pci_device_id),
        static_cast<uint16_t>(attrs.pci_subsystem_vendor_id),
        static_cast<uint16_t>(attrs.pci_subsystem_id),
        static_cast<uint16_t>(attrs.pci_domain),
        bus,
        dev,
        fn,
        pci_bdf,
        get_physical_slot_for_pcie_bdf(pci_bdf)};
    device_info.dma_noncoherent = attrs.dma_noncoherent != 0;
    return device_info;
}

static void send_reset_ioctl(int device_id, uint32_t flags) {
    log_debug(tt::LogUMD, "Attempting to reset PCI device ID {} with flags {}", device_id, flags);
    std::string device_path = fmt::format("/dev/tenstorrent/{}", device_id);
    tt_device_t *dev = nullptr;
    int err = tt_device_open(device_path.c_str(), &dev, O_RDWR | O_CLOEXEC | O_APPEND);
    if (err != 0) {
        UMD_THROW(error::RuntimeError, fmt::format("Failed to open device {}: {}", device_id, strerror(-err)));
    }

    err = tt_device_reset(dev, flags);
    tt_device_close(dev);
    if (err != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Sending reset command failed on device {} with flags {:#x}, KMD returned: {}", device_id, flags, err));
    }
}

tt::ARCH arch_from_pci_device_id(uint16_t device_id) {
    if (device_id == TT_WORMHOLE_PCI_DEVICE_ID) {
        return tt::ARCH::WORMHOLE_B0;
    } else if (device_id == TT_BLACKHOLE_PCI_DEVICE_ID) {
        return tt::ARCH::BLACKHOLE;
    } else if (device_id == TT_QUASAR_PCI_DEVICE_ID) {
        return tt::ARCH::QUASAR;
    }
    return tt::ARCH::Invalid;
}

tt::ARCH PciDeviceInfo::get_arch() const { return arch_from_pci_device_id(this->device_id); }

std::vector<int> PCIDevice::enumerate_devices() {
    ZoneScopedC(tracy::Color::DarkGreen);
    std::vector<int> device_ids;
    std::string path = "/dev/tenstorrent/";

    if (!std::filesystem::exists(path)) {
        return device_ids;
    }

    const char *tt_visible_devices_env = std::getenv("TT_VISIBLE_DEVICES");
    if (!tt_visible_devices_env) {
        return sort_ids_based_on_bdf(get_all_device_ids());
    }

    std::string tt_visible_devices_str(tt_visible_devices_env);
    if (tt_visible_devices_str.empty()) {
        return device_ids;
    }

    std::vector<std::string> device_tokens = utils::split_string_by_comma(tt_visible_devices_str);

    std::map<std::string, int> bdf_to_device_id_map = get_bdf_to_device_id_map();

    std::vector<int> all_device_ids = {};

    for (const auto &[bdf, device_id] : get_bdf_to_device_id_map()) {
        all_device_ids.push_back(device_id);
    }

    std::set<int> filtered_device_ids;

    for (const auto &device_token : device_tokens) {
        // Check if token is BDF format (contains colon and dot).
        bool is_bdf = tt::umd::utils::is_bdf_string(device_token);

        if (is_bdf) {
            bool matched_bdf_pattern = false;
            for (const auto &bdf_to_device_id : bdf_to_device_id_map) {
                if (bdf_to_device_id.first.find(device_token) != std::string::npos) {
                    int device_id = bdf_to_device_id.second;
                    filtered_device_ids.insert(device_id);
                    log_debug(
                        LogUMD,
                        "Added device ID {} with BDF {} because of pattern: {}",
                        device_id,
                        bdf_to_device_id.first,
                        device_token);
                    matched_bdf_pattern = true;
                }
            }

            if (!matched_bdf_pattern) {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format("BDF pattern in TT_VISIBLE_DEVICES: {} did not match any devices.", device_token));
            }

            continue;
        }

        bool is_integer = tt::umd::utils::is_integer_string(device_token);

        if (is_integer) {
            int logical_device_id = std::stoi(device_token);

            if (logical_device_id < 0 || logical_device_id >= all_device_ids.size()) {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format(
                        "Invalid device ID in TT_VISIBLE_DEVICES: {}.  Valid device identifiers are either integers or "
                        "part of the BDF string. Valid integer IDs are between 0 and {}.",
                        device_token,
                        all_device_ids.size() - 1));
            }

            log_debug(
                LogUMD,
                "Added device id {} because of token filter {}.",
                all_device_ids[logical_device_id],
                device_token);

            filtered_device_ids.insert(all_device_ids[logical_device_id]);

        } else {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Invalid device identifier in TT_VISIBLE_DEVICES: {}.  Valid device identifiers are either "
                    "integers or "
                    "part of the BDF string.",
                    device_token));
        }
    }

    for (const int &filtered_device_id : filtered_device_ids) {
        device_ids.push_back(filtered_device_id);
    }

    return sort_ids_based_on_bdf(device_ids);
}

std::vector<int> PCIDevice::sort_ids_based_on_bdf(const std::vector<int> &pci_device_ids) {
    std::vector<int> sorted_ids_based_on_bdf;
    std::map<std::string, int> bdf_to_device_id_map = get_bdf_to_device_id_map();
    std::unordered_set<int> input_ids(pci_device_ids.begin(), pci_device_ids.end());
    std::unordered_set<int> mapped_ids;

    for (const auto &[bdf, device_id] : bdf_to_device_id_map) {
        if (input_ids.count(device_id)) {
            sorted_ids_based_on_bdf.push_back(device_id);
            mapped_ids.insert(device_id);
        }
    }

    // Append any IDs that could not be mapped to a BDF, preserving input order.
    for (int device_id : pci_device_ids) {
        if (!mapped_ids.count(device_id)) {
            log_debug(tt::LogUMD, "Device ID {} could not be mapped to a BDF, appending at end.", device_id);
            sorted_ids_based_on_bdf.push_back(device_id);
        }
    }

    return sorted_ids_based_on_bdf;
}

std::map<int, PciDeviceInfo> PCIDevice::enumerate_devices_info() {
    std::map<int, PciDeviceInfo> infos;
    for (int n : PCIDevice::enumerate_devices()) {
        try {
            infos[n] = read_device_info(fmt::format("/dev/tenstorrent/{}", n));
        } catch (...) {
        }
    }
    return infos;
}

std::optional<int> PCIDevice::get_pci_device_id(int umd_logical_id) {
    std::vector<int> enumerated_ids = PCIDevice::enumerate_devices();
    if (umd_logical_id < 0 || umd_logical_id >= static_cast<int>(enumerated_ids.size())) {
        return std::nullopt;
    }
    return enumerated_ids[umd_logical_id];
}

static int open_pci_device(const std::string &device_path, tt::ARCH arch, const SemVer &kmd_version) {
    int flags = O_RDWR | O_CLOEXEC | power_aware_open_flags(arch, kmd_version);
    log_debug(
        LogUMD,
        fmt::format(
            "Opening device {} in {} mode regarding device power.",
            device_path,
            (flags & O_APPEND) ? "power aware" : "legacy"));
    return open(device_path.c_str(), flags);
}

PCIDevice::PCIDevice(int pci_device_number) :
    device_path(fmt::format("/dev/tenstorrent/{}", pci_device_number)),
    pci_device_num(pci_device_number),
    info(read_device_info(device_path)),
    numa_node(read_sysfs<int>(info, "numa_node", -1)),  // default to -1 if not found
    revision(read_sysfs<uint8_t>(info, "revision")),
    arch(info.get_arch()),
    kmd_version(PCIDevice::read_kmd_version()),
    iommu_enabled(detect_iommu(info)) {
    // The destructor does not run for a constructor that throws, so release whatever was acquired before the throw.
    try {
        construct_resources();
    } catch (...) {
        release_resources();
        throw;
    }
}

void PCIDevice::construct_resources() {
    pci_device_file_desc = open_pci_device(device_path, arch, kmd_version);
    if (kmd_version < KMD_MINIMUM_VERSION) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Running UMD requires KMD version {} or newer.", KMD_MINIMUM_VERSION.to_string()));
    }

    int extra_flags = power_aware_open_flags(arch, kmd_version);
    int ret_code = tt_device_open(device_path.c_str(), &tt_device_handle, extra_flags);

    if (ret_code != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "tt_device_open failed with error code {} for PCI device with device ID {} ({}).",
                ret_code,
                pci_device_num,
                info.pci_bdf));
    }

    uint64_t driver_api_version = 0;
    tt_driver_get_attr(tt_device_handle, tt_driver_attr::TT_DRIVER_API_VERSION, &driver_api_version);

    log_debug(
        LogUMD,
        "Opened PCI device {}; KMD version: {} (API version: {}); IOMMU: {}; DMA: {}",
        pci_device_num,
        kmd_version.to_string(),
        driver_api_version,
        iommu_enabled ? "enabled" : "disabled",
        is_dma_coherent() ? "coherent" : "non-coherent");

    if (!info.dma_noncoherent && kmd_version < KMD_DMA_COHERENCE_INFO) {
        // Older KMDs don't report coherence; keep assuming coherent DMA, as before. That is always right on x86_64,
        // so only warn where a non-coherent platform is possible.
        const std::string msg = fmt::format(
            "PCI device {}: KMD {} does not report whether device DMA is cache-coherent; assuming it is. Hosts with "
            "non-coherent PCIe DMA need KMD {} or newer for correct sysmem.",
            pci_device_num,
            kmd_version.to_string(),
            KMD_DMA_COHERENCE_INFO.to_string());
#if defined(__x86_64__)
        log_debug(LogUMD, "{}", msg);
#else
        log_warning(LogUMD, "{}", msg);
#endif
    }

    UMD_ASSERT(
        arch != tt::ARCH::WORMHOLE_B0 || revision == 0x01, error::RuntimeError, "Wormhole B0 must have revision 0x01");

    // Mapping resource to BAR
    // Resource 0 -> BAR0
    // Resource 1 -> BAR2
    // Resource 2 -> BAR4.
    tt_bar_mappings_t bar_mappings{};
    int mappings_ret = tt_device_query_bar_mappings(tt_device_handle, &bar_mappings);
    if (mappings_ret != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Query mappings failed on device {} ({}): {}", pci_device_num, info.pci_bdf, strerror(-mappings_ret)));
    }

    const tt_bar_mapping_t &bar0_uc_mapping = bar_mappings.resource0_uc;
    const tt_bar_mapping_t &bar2_uc_mapping = bar_mappings.resource1_uc;
    const tt_bar_mapping_t &bar4_uc_mapping = bar_mappings.resource2_uc;

    for (const tt_bar_mapping_t &mapping :
         {bar_mappings.resource0_uc,
          bar_mappings.resource0_wc,
          bar_mappings.resource1_uc,
          bar_mappings.resource1_wc,
          bar_mappings.resource2_uc,
          bar_mappings.resource2_wc}) {
        if (mapping.id == TT_BAR_MAPPING_UNUSED) {
            continue;
        }
        log_trace(
            LogUMD,
            "BAR mapping id {} base {} size {}",
            mapping.id,
            reinterpret_cast<void *>(mapping.base),
            mapping.size);
    }

    if (bar0_uc_mapping.id != TT_BAR_MAPPING_RESOURCE0_UC) {
        UMD_THROW(error::RuntimeError, fmt::format("Device {} has no BAR0 UC mapping.", pci_device_num));
    }

    bar0 = mmap(
        nullptr,
        PCIDevice::bar0_size,
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        pci_device_file_desc,
        bar0_uc_mapping.base + PCIDevice::bar0_mapping_offset);

    if (bar0 == MAP_FAILED) {
        UMD_THROW(error::RuntimeError, fmt::format("BAR0 mapping failed for device {}.", pci_device_num));
    }

    // Map TLB configuration registers. Wormhole has up to 186 TLBs and Blackhole up to 202 TLBs; with
    // approximately 8–12 bytes per TLB configuration register, the maximum required space is about
    // 202 * 12 = 2424 bytes, which fits comfortably in a single 4 KB page.
    tlb_config_space = mmap(
        nullptr,
        tlb_config_space_size,
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        pci_device_file_desc,
        bar0_uc_mapping.base + get_architecture_tlbs(arch).static_cfg_addr);

    if (tlb_config_space == MAP_FAILED) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("TLB configuration registers mapping failed for device {}.", pci_device_num));
    }

    if (arch == tt::ARCH::WORMHOLE_B0) {
        if (bar4_uc_mapping.id != TT_BAR_MAPPING_RESOURCE2_UC) {
            UMD_THROW(error::RuntimeError, fmt::format("Device {} has no BAR4 UC mapping.", pci_device_num));
        }

        bar2_uc_size = bar2_uc_mapping.size;
        bar2_uc = mmap(
            nullptr,
            bar2_uc_mapping.size,
            PROT_READ | PROT_WRITE,
            MAP_SHARED,
            pci_device_file_desc,
            bar2_uc_mapping.base);

        if (bar2_uc == MAP_FAILED) {
            UMD_THROW(error::RuntimeError, fmt::format("BAR2 UC mapping failed for device {}.", pci_device_num));
        }
    } else if (arch == tt::ARCH::BLACKHOLE) {
        // Using UnCachable memory mode. This is used for accessing registers on Blackhole.
        if (bar2_uc_mapping.id != TT_BAR_MAPPING_RESOURCE1_UC) {
            UMD_THROW(error::RuntimeError, fmt::format("Device {} has no BAR2 UC mapping.", pci_device_num));
        }

        bar2_uc_size = bar2_uc_mapping.size;
        bar2_uc = mmap(
            nullptr,
            bar2_uc_mapping.size,
            PROT_READ | PROT_WRITE,
            MAP_SHARED,
            pci_device_file_desc,
            bar2_uc_mapping.base);

        if (bar2_uc == MAP_FAILED) {
            UMD_THROW(error::RuntimeError, fmt::format("BAR2 UC mapping failed for device {}.", pci_device_num));
        }
    }

    allocate_pcie_dma_buffer();
}

void PCIDevice::release_resources() {
    // Closes the tt_device handle, the device file descriptor and every BAR mapping. Safe to call
    // on a partially constructed device: every member is default-initialized to a null/empty state.
    if (tt_device_handle != nullptr) {
        int ret_code = tt_device_close(tt_device_handle);
        if (ret_code != 0) {
            log_warning(
                LogUMD,
                "tt_device_close failed with error code {} for PCI device with device ID {}.",
                ret_code,
                pci_device_num);
        }
        tt_device_handle = nullptr;
    }

    if (pci_device_file_desc >= 0) {
        close(pci_device_file_desc);
    }

    if (bar0 != nullptr && bar0 != MAP_FAILED) {
        munmap(bar0, bar0_size);
    }

    if (tlb_config_space != nullptr && tlb_config_space != MAP_FAILED) {
        munmap(tlb_config_space, tlb_config_space_size);
    }

    if (bar2_uc != nullptr && bar2_uc != MAP_FAILED) {
        munmap(bar2_uc, bar2_uc_size);
    }

    if (dma_buffer.buffer != nullptr && dma_buffer.buffer != MAP_FAILED) {
        TracyFreeN(dma_buffer.buffer, "DMA");
        munmap(dma_buffer.buffer, dma_buffer.size + static_cast<size_t>(sysconf(_SC_PAGESIZE)));
    }
}

PCIDevice::~PCIDevice() { release_resources(); }

uint64_t PCIDevice::map_for_hugepage(void *buffer, size_t size) {
    const uint64_t virtual_address = reinterpret_cast<std::uintptr_t>(buffer);
    const int flags = TT_DMA_FLAG_CONTIGUOUS;

    uint64_t physical_address = 0;
    int ret = tt_pin_pages(tt_device_handle, buffer, size, flags, &physical_address, nullptr);
    if (ret != 0) {
        log_warning(
            LogUMD,
            "Failed to pin pages for hugepage at virtual address {} with size {} and flags {}: {}",
            fmt::format("{:#x}", virtual_address),
            fmt::format("{:#x}", size),
            fmt::format("{:#x}", flags),
            strerror(-ret));
        return 0;
    }

    log_debug(
        LogUMD,
        "Pinning pages for Hugepage: virtual address {:#x} and size {:#x} pinned to physical address {:#x}",
        virtual_address,
        size,
        physical_address);

    return physical_address;
}

bool PCIDevice::is_read_only_page_pinning_supported() const {
    // Use the version cached at construction: this is reached from the mapping path, once per pinned buffer, and
    // read_kmd_version() re-opens and re-parses sysfs on every call.
    return is_iommu_enabled() && kmd_version >= KMD_READ_ONLY_PAGE_PINNING;
}

std::pair<uint64_t, uint64_t> PCIDevice::map_buffer_to_noc(
    void *buffer, size_t size, DeviceBufferAccess device_access) {
    if (device_access == DeviceBufferAccess::READ_ONLY && !is_read_only_page_pinning_supported()) {
        UMD_THROW(
            error::RuntimeError, "Device-read-only page pinning requires KMD 2.9.0 or newer and an active IOMMU.");
    }

    static const auto page_size = sysconf(_SC_PAGESIZE);
    const uint64_t virtual_address = reinterpret_cast<uint64_t>(buffer);

    if (virtual_address % page_size != 0 || size % page_size != 0) {
        UMD_THROW(error::RuntimeError, "Buffer must be page-aligned with a size that is a multiple of the page size.");
    }

    if (size > page_size && !is_iommu_enabled()) {
        UMD_THROW(error::RuntimeError, fmt::format("Cannot map buffer of size {} to NOC with IOMMU disabled.", size));
    }

    if (!is_dma_coherent()) {
        // Pinned pages stay cacheable, and this host's PCIe DMA does not snoop CPU caches: unless the caller does its
        // own cache maintenance, the device reads stale host data and the host reads stale device data. Callers
        // should check uses_uncached_sysmem() first; warn once in case one doesn't.
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            log_warning(
                LogUMD,
                "Pinning cacheable host memory for device {} on a host whose PCIe DMA is not cache-coherent: device "
                "and host may see stale data unless the caller maintains caches.",
                pci_device_num);
        }
    }

    int flags = TT_DMA_FLAG_NOC;
    if (device_access == DeviceBufferAccess::READ_ONLY) {
        flags |= TT_DMA_FLAG_READ_ONLY;
    }

    uint64_t physical_address = 0;
    uint64_t noc_address = 0;
    int ret = tt_pin_pages(tt_device_handle, buffer, size, flags, &physical_address, &noc_address);
    if (ret != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to pin pages for DMA buffer at virtual address {:#x} with size {:#x} and flags {:#x}: {}",
                virtual_address,
                size,
                flags,
                strerror(-ret)));
    }

    log_debug(
        LogUMD,
        "Pinning pages for DMA: virtual address {:#x} and size {:#x} pinned to physical address {:#x} and mapped to "
        "noc address {:#x}",
        virtual_address,
        size,
        physical_address,
        noc_address);

    return {noc_address, physical_address};
}

std::pair<uint64_t, uint64_t> PCIDevice::map_hugepage_to_noc(void *hugepage, size_t size) {
    static const auto page_size = sysconf(_SC_PAGESIZE);
    const uint64_t virtual_address = reinterpret_cast<uint64_t>(hugepage);

    if (size > (1 << 30)) {
        UMD_THROW(error::RuntimeError, "Not a hugepage.");
    }

    if (virtual_address % page_size != 0 || size % page_size != 0) {
        UMD_THROW(error::RuntimeError, "Buffer must be page-aligned with a size that is a multiple of the page size.");
    }

    if (is_iommu_enabled()) {
        // IOMMU is enabled, so we don't need huge pages.
        log_warning(LogUMD, "Mapping a hugepage with IOMMU enabled.");
    }

    const int flags = TT_DMA_FLAG_CONTIGUOUS | TT_DMA_FLAG_NOC;

    uint64_t physical_address = 0;
    uint64_t noc_address = 0;
    int ret = tt_pin_pages(tt_device_handle, hugepage, size, flags, &physical_address, &noc_address);
    if (ret != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to pin pages for hugepage at virtual address {:#x} with size {:#x} and flags {:#x}: {}",
                virtual_address,
                size,
                flags,
                strerror(-ret)));
    }

    log_debug(
        LogUMD,
        "Pinning pages for Hugepage: virtual address {:#x} and size {:#x} pinned to physical address {:#x} and mapped "
        "to noc address {:#x}",
        virtual_address,
        size,
        physical_address,
        noc_address);

    return {noc_address, physical_address};
}

uint64_t PCIDevice::map_for_dma(void *buffer, size_t size, DeviceBufferAccess device_access) {
    static const auto page_size = sysconf(_SC_PAGESIZE);

    const uint64_t virtual_address = reinterpret_cast<uint64_t>(buffer);
    int flags = is_iommu_enabled() ? TT_DMA_FLAG_NONE : TT_DMA_FLAG_CONTIGUOUS;
    if (device_access == DeviceBufferAccess::READ_ONLY) {
        if (!is_read_only_page_pinning_supported()) {
            UMD_THROW(
                error::RuntimeError, "Device-read-only page pinning requires KMD 2.9.0 or newer and an active IOMMU.");
        }
        flags |= TT_DMA_FLAG_READ_ONLY;
    }

    if (virtual_address % page_size != 0 || size % page_size != 0) {
        UMD_THROW(error::RuntimeError, "Buffer must be page-aligned with a size that is a multiple of the page size.");
    }

    uint64_t physical_address = 0;
    int ret = tt_pin_pages(tt_device_handle, buffer, size, flags, &physical_address, nullptr);
    if (ret != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to pin pages for DMA buffer at virtual address {:#x} with size {:#x} and flags {:#x}: {}",
                virtual_address,
                size,
                flags,
                strerror(-ret)));
    }

    log_debug(
        LogUMD,
        "Pinning pages for DMA: virtual address {:#x} and size {:#x} pinned to physical address {:#x} without mapping "
        "to noc",
        virtual_address,
        size,
        physical_address);

    return physical_address;
}

void PCIDevice::unmap_for_dma(void *buffer, size_t size) {
    static const auto page_size = sysconf(_SC_PAGESIZE);

    const uint64_t virtual_address = reinterpret_cast<uint64_t>(buffer);

    if (virtual_address % page_size != 0 || size % page_size != 0) {
        UMD_THROW(error::RuntimeError, "Buffer must be page-aligned with a size that is a multiple of the page size.");
    }

    int ret = tt_unpin_pages(tt_device_handle, buffer, size);
    if (ret != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to unpin pages for DMA buffer at virtual address {:#x} and size {:#x}: {}",
                virtual_address,
                size,
                strerror(-ret)));
    }

    log_debug(LogUMD, "Unpinning pages for DMA: virtual address {:#x} and size {:#x}", virtual_address, size);
}

SemVer PCIDevice::read_kmd_version() {
    constexpr std::string_view path = "/sys/module/tenstorrent/version";
    std::ifstream file{std::string(path)};

    if (!file.is_open()) {
        log_warning(LogUMD, "Failed to open file: {}", path);
        return SemVer{0, 0, 0};
    }

    std::string version_str;
    std::getline(file, version_str);

    return SemVer(version_str);
}

SemVer PCIDevice::read_kernel_version() {
    struct utsname uts {};

    if (uname(&uts) != 0) {
        log_warning(LogUMD, "uname() failed: {}", strerror(errno));
        return SemVer{0, 0, 0};
    }

    // uts.release looks like "5.15.0-91-generic"; SemVer's parser reads leading digits of each
    // dot-separated field and stops at the first non-digit, so the "-91-generic" tail of the
    // patch field is naturally dropped.
    return SemVer(uts.release);
}

// Best-effort list of the other processes holding the device open, for the TLB exhaustion error message.
// The KMD lists one pid per open fd, so it includes this process and repeats processes holding several fds.
// Processes in another PID namespace (e.g. another container) show up as 0.
static std::string describe_other_device_holders(int pci_device_num) {
    const std::string pids_path = fmt::format("/proc/driver/tenstorrent/{}/pids", pci_device_num);
    std::ifstream pids_file(pids_path);
    if (!pids_file.is_open()) {
        return fmt::format("Could not read {} to list processes holding the device (requires KMD 2.5.0+).", pids_path);
    }
    std::set<pid_t> other_pids;
    pid_t pid;
    while (pids_file >> pid) {
        if (pid != getpid()) {
            other_pids.insert(pid);
        }
    }
    if (pids_file.bad()) {
        return fmt::format("Could not read {} to list processes holding the device.", pids_path);
    }
    if (other_pids.empty()) {
        return "No other process holds this device open.";
    }
    std::string description = "Other processes holding this device open:";
    for (const pid_t other_pid : other_pids) {
        if (other_pid == 0) {
            description += "\n    pid not visible from this PID namespace (e.g. another container)";
            continue;
        }
        std::ifstream comm_file(fmt::format("/proc/{}/comm", other_pid));
        std::string comm;
        std::getline(comm_file, comm);
        description += fmt::format("\n    pid {} ({})", other_pid, comm.empty() ? "name unavailable" : comm);
    }
    return description;
}

std::unique_ptr<TlbHandle> PCIDevice::allocate_tlb(
    const size_t tlb_size, const TlbMapping tlb_mapping, const bool verify_config) {
    ZoneScopedC(tracy::Color::Cyan);
    try {
        return std::make_unique<SiliconTlbHandle>(*this, tlb_size, tlb_mapping, verify_config);
    } catch (const std::exception &e) {
        const std::string holders = describe_other_device_holders(pci_device_num);
        if (read_kmd_version() < SemVer(2, 6, 0)) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Failed to allocate TLB window. Note that the resource might be exhausted by some other hung "
                    "process.\n{}\nError: {}",
                    holders,
                    e.what()));
        }
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to allocate TLB window. Look at /sys/kernel/debug/tenstorrent/{}/mappings for more "
                "information.\n{}\nError: {}",
                pci_device_num,
                holders,
                e.what()));
    }
}

void PCIDevice::configure_tlb(
    const uint32_t tlb_index, tt_tlb_t *tlb_handle, const tlb_data &tlb_config, const bool verify) {
    // Get the TLB configuration for this index.
    const ArchitectureTlbs &arch_tlbs = get_architecture_tlbs(arch);
    auto tlb_configuration = arch_tlbs.get_configuration(tlb_index);

    // Where the configuration registers are not reachable from the host, the driver owns them and
    // programs the window for us. The driver rejects an address that is not aligned to the window.
    // Nothing is posted, so there is no read-back to do.
    if (!arch_tlbs.cfg_registers_host_writable) {
        UMD_ASSERT(
            tlb_handle != nullptr,
            error::RuntimeError,
            fmt::format(
                "TLB index {} has no driver handle, and {} cannot configure a window without one.",
                tlb_index,
                arch_to_str(arch)));

        // A window the driver programs is flat over system physical address space: the entry is a
        // target address plus the AXI attributes its accesses carry (noncacheable). The
        // address already names its target, so a coordinate or multicast is refused rather than
        // dropped, which would map the window somewhere the caller did not ask for. The entry has no
        // NOC selector, ordering, linking or virtual channel either, so a caller that set one asked
        // for something this window cannot do.
        UMD_ASSERT(
            tlb_config.x_start == 0 && tlb_config.y_start == 0 && tlb_config.x_end == 0 && tlb_config.y_end == 0,
            error::RuntimeError,
            fmt::format(
                "A flat address already names its target, so a window travels with no coordinate; cores ({}, {}) to "
                "({}, {}) cannot be honoured.",
                tlb_config.x_start,
                tlb_config.y_start,
                tlb_config.x_end,
                tlb_config.y_end));
        UMD_ASSERT(
            tlb_config.mcast == 0,
            error::RuntimeError,
            "There is no multicast on this path, so a window cannot cover a grid of cores.");

        const auto refuse = [&](const char *name, const uint64_t value) {
            UMD_ASSERT(
                value == 0,
                error::RuntimeError,
                fmt::format(
                    "TLB index {}: a window the driver programs is flat over system physical address "
                    "space and cannot carry {} (got {:#x}).",
                    tlb_index,
                    name,
                    value));
        };
        refuse("noc_sel", tlb_config.noc_sel);
        refuse("ordering", tlb_config.ordering);
        refuse("linked", tlb_config.linked);
        refuse("static_vc", tlb_config.static_vc);
        refuse("static_vc_buddy", tlb_config.static_vc_buddy);
        refuse("static_vc_class", tlb_config.static_vc_class);

        // The entry does carry the non-cacheable bit, but only as one bit. Range-check before
        // narrowing, so an out-of-range value is reported rather than silently truncated.
        UMD_ASSERT(
            tlb_config.noncacheable <= 1,
            error::RuntimeError,
            fmt::format(
                "TLB index {}: noncacheable is {:#x}, but the entry carries it as a single bit.",
                tlb_index,
                tlb_config.noncacheable));

        tt_noc_addr_config_t config = {};
        config.addr = tlb_config.local_offset;
        config.noncacheable = static_cast<uint8_t>(tlb_config.noncacheable);

        const int ret = tt_tlb_map(tt_device_handle, tlb_handle, &config);
        UMD_ASSERT(
            ret == 0,
            error::RuntimeError,
            fmt::format(
                "Failed to configure TLB index {} at address {:#x} through the driver: {}.",
                tlb_index,
                tlb_config.local_offset,
                strerror(-ret)));

        log_trace(LogUMD, "Configured TLB index {} via the driver at address 0x{:x}", tlb_index, config.addr);
        return;
    }

    // The registers hold the window's index within its size class, not a byte address, so the
    // offset is divided down before it is packed.
    tlb_data register_config = tlb_config;
    register_config.local_offset = tlb_config.local_offset / tlb_configuration.size;

    // Apply the architecture-specific bit field offsets to pack the TLB data.
    auto [lower_64, upper_64] = register_config.apply_offset(tlb_configuration.offset);

    // Calculate the register address for this TLB index using architecture-specific register size.
    const uint64_t tlb_cfg_reg_size_bytes = arch_tlbs.cfg_reg_size_bytes;
    uint64_t tlb_register_addr = tlb_index * tlb_cfg_reg_size_bytes;

    // Write to the appropriate location in BAR0.
    // Use 32-bit stores throughout: on aarch64, Device/UC memory (which is how PCIe config
    // registers are mapped) requires natural alignment for all accesses. Blackhole registers
    // are 12 bytes apart (index * 12), making odd indices 4-byte aligned but NOT 8-byte aligned.
    // A 64-bit store to a non-8-byte-aligned Device/UC address causes SIGBUS on aarch64.
    // 32-bit stores only require 4-byte alignment, which index * 12 always satisfies.
    volatile uint32_t *tlb_reg_ptr =
        reinterpret_cast<volatile uint32_t *>(static_cast<char *>(tlb_config_space) + tlb_register_addr);

    // Write the TLB register values
    // Wormhole uses 64-bit registers (8 bytes), Blackhole uses 96-bit registers (12 bytes).
    const std::array<uint32_t, 3> config_words = {
        static_cast<uint32_t>(lower_64), static_cast<uint32_t>(lower_64 >> 32), static_cast<uint32_t>(upper_64)};
    const size_t num_config_words = (arch == tt::ARCH::BLACKHOLE) ? 3 : 2;
    for (size_t i = 0; i < num_config_words; i++) {
        tlb_reg_ptr[i] = config_words[i];
    }

    // MMIO writes are posted, so read the low 64 bits back to prove the mapping is live before
    // anything uses it. Costs a PCIe round trip, hence opt-in.
    if (verify) {
        static constexpr auto TLB_CONFIG_BUSY_POLL_WINDOW =
            std::chrono::duration_cast<std::chrono::microseconds>(timeout::MMIO_OP_TIMEOUT);
        static constexpr auto TLB_CONFIG_POLL_INTERVAL = std::chrono::microseconds(1);

        const bool config_landed = utils::poll_until(
            [&]() { return (tlb_reg_ptr[0] == config_words[0]) && (tlb_reg_ptr[1] == config_words[1]); },
            timeout::MMIO_OP_TIMEOUT,
            TLB_CONFIG_BUSY_POLL_WINDOW,
            TLB_CONFIG_POLL_INTERVAL);

        UMD_ASSERT(
            config_landed,
            error::RuntimeError,
            fmt::format(
                "TLB index {} did not read back the configuration written to it (wrote {:#x} {:#x}, read {:#x} {:#x}). "
                "The window is either not responding or is being written by another owner.",
                tlb_index,
                config_words[0],
                config_words[1],
                tlb_reg_ptr[0],
                tlb_reg_ptr[1]));
    }

    log_trace(
        LogUMD,
        "Configured TLB index {} at address 0x{:x} with lower=0x{:x}, upper=0x{:x} "
        "[local_offset={}, x_end={}, y_end={}, x_start={}, y_start={}, noc_sel={}, mcast={}, ordering={}, linked={}, "
        "static_vc={}]",
        tlb_index,
        tlb_register_addr,
        lower_64,
        upper_64,
        tlb_config.local_offset,
        tlb_config.x_end,
        tlb_config.y_end,
        tlb_config.x_start,
        tlb_config.y_start,
        tlb_config.noc_sel,
        tlb_config.mcast,
        tlb_config.ordering,
        tlb_config.linked,
        tlb_config.static_vc);
}

void PCIDevice::send_reset_ioctl_to_devices(
    const std::unordered_set<int> &pci_target_devices, TenstorrentResetDevice flags, bool ignore_failures) {
    for (int n : PCIDevice::enumerate_devices()) {
        // Since TT_VISIBLE_DEVICES and pci_target_devices filtering is decoupled now, we need
        // to check if the device is in the pci_target_devices set.
        if (!pci_target_devices.empty() && pci_target_devices.find(n) == pci_target_devices.end()) {
            continue;
        }
        try {
            send_reset_ioctl(n, static_cast<uint32_t>(flags));
        } catch (error::UmdBaseException &e) {
            if (!ignore_failures) {
                throw;
            }
            log_error(LogUMD, "Sending reset ioctl to device {} failed: {}", n, e.what());
        }
    }
}

uint8_t PCIDevice::read_command_byte(const int pci_device_num) {
    auto device_info = read_device_info(fmt::format("/dev/tenstorrent/{}", pci_device_num));

    auto command_byte = try_read_config_byte(device_info, 4);
    if (!command_byte) {
        const auto sysfs_path = fmt::format(
            "/sys/bus/pci/devices/{:04x}:{:02x}:{:02x}.{:x}/{}",
            device_info.pci_domain,
            device_info.pci_bus,
            device_info.pci_device,
            device_info.pci_function);
        UMD_THROW(error::RuntimeError, fmt::format("Failed reading or parsing sysfs config: {}", sysfs_path));
    }
    return *command_byte;
}

bool PCIDevice::try_allocate_pcie_dma_buffer_iommu(const size_t dma_buf_size) {
    const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t dma_buf_alloc_size = dma_buf_size + page_size;  // completion flag page

    void *dma_buf_mapping =
        mmap(nullptr, dma_buf_alloc_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_POPULATE, -1, 0);

    try {
        uint64_t iova = map_for_dma(dma_buf_mapping, dma_buf_alloc_size);

        dma_buffer.buffer = static_cast<uint8_t *>(dma_buf_mapping);
        dma_buffer.completion = static_cast<uint8_t *>(dma_buf_mapping) + dma_buf_size;
        dma_buffer.buffer_pa = iova;
        dma_buffer.completion_pa = iova + dma_buf_size;
        dma_buffer.size = dma_buf_size;
        TracyAllocN(dma_buffer.buffer, dma_buf_alloc_size, "DMA");

        return true;
    } catch (...) {
        log_debug(LogUMD, "Failed to allocate PCIe DMA buffer of size {} with IOMMU enabled.", dma_buf_size);
        munmap(dma_buf_mapping, dma_buf_alloc_size);
        return false;
    }
}

bool PCIDevice::is_dma_coherent() const {
    // The KMD is the single source of truth: it reports the platform's description of the device (DT dma-coherent /
    // ACPI _CCA). Nothing in user space can override it.
    return !info.dma_noncoherent;
}

bool PCIDevice::uses_uncached_sysmem() const {
    // Single policy point for non-coherent hosts. Without host cache maintenance the uncached KMD buffer is the only
    // safe sysmem; a cache-maintenance path would make this false where it is usable.
    return !is_dma_coherent();
}

std::tuple<void *, uint64_t, uint64_t> PCIDevice::allocate_noc_dma_buffer(size_t size, uint8_t buf_index) {
    void *mapping = nullptr;
    uint64_t dma_address = 0;
    uint64_t noc_address = 0;
    int ret =
        tt_allocate_dma_buf(tt_device_handle, buf_index, size, TT_DMA_FLAG_NOC, &mapping, &dma_address, &noc_address);
    if (ret != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Failed to allocate a {:#x}-byte NOC-mapped KMD DMA buffer: {}", size, strerror(-ret)));
    }
    return {mapping, dma_address, noc_address};
}

bool PCIDevice::try_allocate_pcie_dma_buffer_no_iommu(const size_t dma_buf_size) {
    const uint64_t page_size = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    const uint64_t dma_buf_alloc_size = dma_buf_size + page_size;  // completion flag page

    void *buffer = nullptr;
    uint64_t physical_address = 0;
    int ret = tt_allocate_dma_buf(
        tt_device_handle, 0, dma_buf_alloc_size, TT_DMA_FLAG_NONE, &buffer, &physical_address, nullptr);
    if (ret != 0) {
        // Buffers allocated but not mapped can't be deallocated until the fd is
        // closed, but since this is a temporary hack we just retry with a
        // smaller size.
        log_debug(LogUMD, "Failed to allocate DMA buffer of size {}: {}", dma_buf_alloc_size, strerror(-ret));
        return false;
    }

    log_debug(LogUMD, "Allocated PCIe DMA buffer of size {} for PCI device {}.", dma_buf_alloc_size, pci_device_num);
    dma_buffer.buffer = static_cast<uint8_t *>(buffer);
    dma_buffer.completion = static_cast<uint8_t *>(buffer) + dma_buf_size;
    dma_buffer.buffer_pa = physical_address;
    dma_buffer.completion_pa = physical_address + dma_buf_size;
    dma_buffer.size = dma_buf_size;
    TracyAllocN(dma_buffer.buffer, dma_buf_alloc_size, "DMA");
    return true;
}

void PCIDevice::allocate_pcie_dma_buffer() {
    if (arch != tt::ARCH::WORMHOLE_B0 && arch != tt::ARCH::BLACKHOLE) {
        // DMA buffer is only supported on Wormhole B0 and Blackhole.
        return;
    }
    // DMA buffer allocation.
    // 512KB is the empirical sweet spot for per-chunk DMA throughput
    // Measured different dma buffer sizes scaling, observations on https://github.com/tenstorrent/tt-umd/issues/2454
    // If that fails, we will try smaller sizes until we can't allocate even single page.
    // + 0x1000 is for the completion page.  Since this entire implementation
    // is a temporary hack until it's implemented in the driver, we'll need to
    // poll a completion page to know when the DMA is done instead of receiving
    // an interrupt.

    uint32_t dma_buf_size = 512 * 1024;  // 512 KB
    static const uint32_t page_size = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));

    while (dma_buf_size >= page_size) {
        bool dma_buf_allocation_success = false;

        // The IOMMU path pins cacheable user memory, which non-coherent hosts would read stale; the KMD buffer is
        // uncached there and works with or without translation.
        if (is_iommu_enabled() && is_dma_coherent()) {
            dma_buf_allocation_success = try_allocate_pcie_dma_buffer_iommu(dma_buf_size);
        } else {
            dma_buf_allocation_success = try_allocate_pcie_dma_buffer_no_iommu(dma_buf_size);
        }

        if (dma_buf_allocation_success) {
            break;
        }

        dma_buf_size >>= 1;
    }
}

tt::ARCH PCIDevice::get_pcie_arch() {
    static bool enumerated_devices = false;
    static tt::ARCH cached_arch = tt::ARCH::Invalid;
    if (!enumerated_devices) {
        auto devices = PCIDevice::enumerate_devices_info();
        if (devices.empty()) {
            return tt::ARCH::Invalid;
        }
        enumerated_devices = true;
        cached_arch = devices.begin()->second.get_arch();
        return cached_arch;
    }

    return cached_arch;
}

bool PCIDevice::is_arch_agnostic_reset_supported() { return PCIDevice::read_kmd_version() >= KMD_ARCH_AGNOSTIC_RESET; }

bool PCIDevice::is_tlb_dmabuf_export_supported() {
    return PCIDevice::read_kmd_version() >= KMD_TLB_DMABUF_EXPORT &&
           PCIDevice::read_kernel_version() >= MIN_KERNEL_TLB_DMABUF_EXPORT;
}

bool PCIDevice::is_device_events_supported() { return PCIDevice::read_kmd_version() >= KMD_READ_EVENTS; }

// Follows the driver's documented export sequence directly (ALLOCATE_TLB, CONFIGURE_TLB,
// EXPORT_TLB_DMABUF, FREE_TLB) rather than going through TlbHandle/TlbWindow.
int PCIDevice::export_tlb_dmabuf(
    const size_t window_size, const tlb_data &config, const uint64_t offset, const uint64_t size) {
    UMD_ASSERT(
        is_tlb_dmabuf_export_supported(),
        error::RuntimeError,
        fmt::format(
            "Exporting a TLB window as a dma-buf requires KMD {} or newer and kernel {} or newer, but this system "
            "runs KMD {} and kernel {}.",
            KMD_TLB_DMABUF_EXPORT.str(),
            MIN_KERNEL_TLB_DMABUF_EXPORT.str(),
            read_kmd_version().str(),
            read_kernel_version().str()));

    tt_tlb_t *tlb = nullptr;
    int ret = tt_tlb_alloc(tt_device_handle, window_size, TT_MMIO_CACHE_MODE_WC, &tlb);
    if (ret != 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to allocate a {} byte TLB window to export as a dma-buf: {}", window_size, strerror(-ret)));
    }

    // No TlbHandle owns this window, so every path below releases it explicitly. Any new exit added
    // here must do the same, or the window leaks out of the allocation pool until the process exits.
    tt_noc_addr_config_t noc_config{};
    noc_config.addr = config.local_offset;
    noc_config.x_end = static_cast<uint16_t>(config.x_end);
    noc_config.y_end = static_cast<uint16_t>(config.y_end);
    noc_config.x_start = static_cast<uint16_t>(config.x_start);
    noc_config.y_start = static_cast<uint16_t>(config.y_start);
    noc_config.noc = static_cast<uint8_t>(config.noc_sel);
    noc_config.mcast = static_cast<uint8_t>(config.mcast);
    noc_config.ordering = static_cast<uint8_t>(config.ordering);
    noc_config.static_vc = static_cast<uint8_t>(config.static_vc);
    noc_config.noncacheable = static_cast<uint8_t>(config.noncacheable);

    ret = tt_tlb_map(tt_device_handle, tlb, &noc_config);
    if (ret != 0) {
        tt_tlb_free(tt_device_handle, tlb);
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to configure TLB window for a dma-buf export at NOC address {:#x} on core ({}, {}): {}",
                config.local_offset,
                config.x_end,
                config.y_end,
                strerror(-ret)));
    }

    int fd = -1;
    ret = tt_tlb_export_dmabuf(tt_device_handle, tlb, offset, size, &fd);
    if (ret != 0) {
        tt_tlb_free(tt_device_handle, tlb);
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to export TLB window as a dma-buf (offset {:#x}, size {}): {}", offset, size, strerror(-ret)));
    }

    // Released on success as well: the driver keeps the window pinned for as long as the fd is open.
    tt_tlb_free(tt_device_handle, tlb);

    return fd;
}

/**
 * The library's flag is the driver's flag under another name; translating rather than handing a
 * value through keeps this interface from inheriting the driver's numbering. A closed set of
 * spaces also leaves no room for an unsupported bit to arrive and be quietly dropped.
 */
static uint32_t to_library_flags(const NocAddressSpace space) {
    return space == NocAddressSpace::DeviceLocal ? TT_NOC_FLAG_KLA : TT_NOC_FLAG_NONE;
}

uint64_t PCIDevice::noc_read_scalar(const uint64_t addr, const uint32_t width, const NocAddressSpace space) {
    uint64_t value = 0;
    const int ret = tt_noc_read_scalar(tt_device_handle, addr, &value, width, to_library_flags(space));

    UMD_ASSERT(
        ret == 0,
        error::RuntimeError,
        fmt::format("Reading {} bytes at 0x{:x} failed: {}.", width, addr, strerror(-ret)));

    return value;
}

void PCIDevice::noc_write_scalar(
    const uint64_t addr, const uint64_t value, const uint32_t width, const NocAddressSpace space) {
    const int ret = tt_noc_write_scalar(tt_device_handle, addr, value, width, to_library_flags(space));

    UMD_ASSERT(
        ret == 0,
        error::RuntimeError,
        fmt::format("Writing {} bytes at 0x{:x} failed: {}.", width, addr, strerror(-ret)));
}

bool PCIDevice::supports_power_state_requests() const {
    return arch == tt::ARCH::BLACKHOLE && kmd_version >= KMD_POWER_STATE;
}

bool PCIDevice::update_power_flags(uint16_t mask, uint16_t value) {
    if (!supports_power_state_requests()) {
        log_debug(LogUMD, "Power state management is not supported on device {}.", pci_device_num);
        return false;
    }

    // Held across the ioctl so concurrent updates reach the KMD in the order they were merged.
    std::lock_guard<std::mutex> lock(power_flags_mutex_);
    const uint16_t new_flags = (power_flags_ & ~mask) | (value & mask);
    const int ret = tt_device_set_power_state(tt_device_handle, new_flags, KMD_POWER_FLAG_BITS);
    UMD_ASSERT(
        ret == 0,
        error::RuntimeError,
        fmt::format("Setting power state failed on device {}: {}", pci_device_num, strerror(-ret)));
    power_flags_ = new_flags;
    return true;
}

std::vector<int> PCIDevice::get_all_device_ids() {
    std::vector<int> device_ids;
    std::string path = "/dev/tenstorrent/";

    if (!std::filesystem::exists(path)) {
        return device_ids;
    }

    // Enumerate all devices, ignoring TT_VISIBLE_DEVICES.
    for (const auto &entry : std::filesystem::directory_iterator(path)) {
        std::string filename = entry.path().filename().string();
        if (tt::umd::utils::is_integer_string(filename)) {
            int pci_device_id = std::stoi(filename);
            device_ids.push_back(pci_device_id);
        }
    }

    return device_ids;
}

std::map<std::string, int> PCIDevice::get_bdf_to_device_id_map() {
    std::map<std::string, int> bdf_to_device_id;

    for (int device_id : get_all_device_ids()) {
        try {
            PciDeviceInfo device_info = read_device_info(fmt::format("/dev/tenstorrent/{}", device_id));
            bdf_to_device_id[device_info.pci_bdf] = device_id;
        } catch (...) {
            // Ignore failed reads and continue with next device.
        }
    }

    return bdf_to_device_id;
}

}  // namespace tt::umd
