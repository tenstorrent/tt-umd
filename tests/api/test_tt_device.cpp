// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tests/test_utils/device_test_utils.hpp"
#include "tests/test_utils/setup_risc_cores.hpp"
#include "tests/test_utils/test_api_common.hpp"
#include "tt-umd-workload/chip/chip.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/arch/architecture_registers.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/system_memory/system_memory_buffer.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_error.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/semver.hpp"

using namespace tt;
using namespace tt::umd;

TEST(ApiTTDeviceTest, EnumeratedDevicesCanBeCreated) {
    for (int device_id : enumerate_tt_devices()) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(device_id);
        EXPECT_EQ(tt_device->get_communication_device_id(), device_id);
    }
}

TEST(ApiTTDeviceTest, EnumerateUnsupportedTransportThrows) {
    EXPECT_THROW(enumerate_tt_devices(IODeviceType::JTAG), error::UmdException<error::RuntimeError>);
}

TEST(ApiTTDeviceTest, ArchMatchesCreatedDevice) {
    for (int device_id : enumerate_tt_devices()) {
        EXPECT_EQ(get_tt_device_arch(device_id), create_tt_device(device_id)->get_arch());
    }
}

TEST(ApiTTDeviceTest, ArchUnsupportedTransportThrows) {
    EXPECT_THROW(get_tt_device_arch(0, IODeviceType::JTAG), error::UmdException<error::RuntimeError>);
}

TEST(ApiTTDeviceTest, BasicTTDeviceIO) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    std::vector<uint32_t> data_write = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    std::vector<uint32_t> data_read(data_write.size(), 0);

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();

        CoreCoord tensix_core = soc_desc.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        tt_device->write_data(data_write.data(), tensix_core, SAFE_IO_L1_ADDRESS, data_write.size() * sizeof(uint32_t));

        tt_device->read_data(data_read.data(), tensix_core, SAFE_IO_L1_ADDRESS, data_read.size() * sizeof(uint32_t));

        ASSERT_EQ(data_write, data_read);

        data_read = std::vector<uint32_t>(data_write.size(), 0);

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(ApiTTDeviceTest, TTDeviceRegIO) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    std::vector<uint32_t> data_write0 = {1};
    std::vector<uint32_t> data_write1 = {2};
    std::vector<uint32_t> data_read(data_write0.size(), 0);

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();
        uint64_t address = get_architecture_registers(tt_device->get_arch()).riscv_debug_bus_cntl_reg;

        const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();

        CoreCoord tensix_core = soc_desc.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        tt_device->write_ctrl(data_write0.data(), tensix_core, address, data_write0.size() * sizeof(uint32_t));
        tt_device->read_ctrl(data_read.data(), tensix_core, address, data_read.size() * sizeof(uint32_t));
        ASSERT_EQ(data_write0, data_read);
        data_read = std::vector<uint32_t>(data_write0.size(), 0);

        tt_device->write_ctrl(data_write1.data(), tensix_core, address, data_write1.size() * sizeof(uint32_t));
        tt_device->read_ctrl(data_read.data(), tensix_core, address, data_read.size() * sizeof(uint32_t));
        ASSERT_EQ(data_write1, data_read);
        data_read = std::vector<uint32_t>(data_write0.size(), 0);

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(ApiTTDeviceTest, TTDeviceReg64BitAccessThrowsOutsideQuasar) {
    for (int pci_device_id : PCIDevice::enumerate_devices()) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->init_device();
        if (tt_device->get_arch() == tt::ARCH::QUASAR) {
            continue;
        }
        CoreCoord tensix_core = tt_device->get_soc_descriptor().get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        uint64_t buf = 0;
        EXPECT_ANY_THROW(tt_device->read_ctrl(
            &buf, tensix_core, SAFE_IO_L1_ADDRESS, sizeof(buf), NocId::NOC0, RegisterAccessWidth::BITS64));
        EXPECT_ANY_THROW(tt_device->write_ctrl(
            &buf, tensix_core, SAFE_IO_L1_ADDRESS, sizeof(buf), NocId::NOC0, RegisterAccessWidth::BITS64));
    }
}

TEST(ApiTTDeviceTest, TTDeviceRegUnalignedThrows) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();
        CoreCoord tensix_core = soc_desc.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        uint32_t buf = 0;

        EXPECT_ANY_THROW(tt_device->write_ctrl(&buf, tensix_core, SAFE_IO_L1_ADDRESS + 1, sizeof(buf)));
        EXPECT_ANY_THROW(tt_device->read_ctrl(&buf, tensix_core, SAFE_IO_L1_ADDRESS + 1, sizeof(buf)));

        EXPECT_ANY_THROW(tt_device->write_ctrl(&buf, tensix_core, SAFE_IO_L1_ADDRESS, 5));
        EXPECT_ANY_THROW(tt_device->read_ctrl(&buf, tensix_core, SAFE_IO_L1_ADDRESS, 5));

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(ApiTTDeviceTest, TTDeviceGetBoardType) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        BoardType board_type = tt_device->get_board_type();

        EXPECT_TRUE(
            board_type == BoardType::N150 || board_type == BoardType::N300 || board_type == BoardType::P100 ||
            board_type == BoardType::P150 || board_type == BoardType::P300 || board_type == BoardType::UBB ||
            board_type == BoardType::UBB_BLACKHOLE || board_type == BoardType::UBB_BLACKHOLE_CF ||
            board_type == BoardType::UBB_BLACKHOLE_2);

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(ApiTTDeviceTest, PcieInterfacePhysicalSlot) {
    for (const auto& [pci_device_id, device_info] : PCIDevice::enumerate_devices_info()) {
        std::unique_ptr<TTDevice> tt_device = TTDevice::create(pci_device_id);
        PcieInterface* pcie_interface = tt_device->get_pcie_interface();
        if (pcie_interface == nullptr) {
            continue;
        }
        EXPECT_EQ(pcie_interface->get_physical_slot(), device_info.physical_slot);
    }
}

TEST(ApiTTDeviceTest, PcieInterfaceDeviceInfo) {
    for (const auto& [pci_device_id, pci_info] : PCIDevice::enumerate_devices_info()) {
        std::unique_ptr<TTDevice> tt_device = TTDevice::create(pci_device_id);
        PcieInterface* pcie_interface = tt_device->get_pcie_interface();
        if (pcie_interface == nullptr) {
            continue;
        }
        const PcieDeviceInfo device_info = pcie_interface->get_device_info();
        EXPECT_EQ(device_info.domain, pci_info.pci_domain);
        EXPECT_EQ(device_info.bus, pci_info.pci_bus);
        EXPECT_EQ(device_info.device, pci_info.pci_device);
        EXPECT_EQ(device_info.function, pci_info.pci_function);
        EXPECT_EQ(device_info.subsystem_id, pci_info.subsystem_id);
        EXPECT_EQ(device_info.physical_slot, pci_info.physical_slot);
        // Tenstorrent cards are at most x16, and a trained link has at least one lane.
        if (device_info.lane_count.has_value()) {
            EXPECT_GE(*device_info.lane_count, 1u);
            EXPECT_LE(*device_info.lane_count, 16u);
        }
    }
}

TEST(ApiTTDeviceTest, PcieInfoBeforeOpenMatchesOpenedDevice) {
    for (int pci_device_id : PCIDevice::enumerate_devices()) {
        const PcieDeviceInfo info_before_open = get_tt_device_pcie_info(pci_device_id);

        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        PcieInterface* pcie_interface = tt_device->get_pcie_interface();
        ASSERT_NE(pcie_interface, nullptr);
        const PcieDeviceInfo opened_info = pcie_interface->get_device_info();
        EXPECT_EQ(info_before_open.domain, opened_info.domain);
        EXPECT_EQ(info_before_open.bus, opened_info.bus);
        EXPECT_EQ(info_before_open.device, opened_info.device);
        EXPECT_EQ(info_before_open.function, opened_info.function);
        EXPECT_EQ(info_before_open.subsystem_id, opened_info.subsystem_id);
        EXPECT_EQ(info_before_open.iommu_enabled, opened_info.iommu_enabled);
    }
}

TEST(ApiTTDeviceTest, PcieInfoBeforeOpenThrowsForMissingDevice) {
    EXPECT_THROW(get_tt_device_pcie_info(9999), std::runtime_error);
}

TEST(ApiTTDeviceTest, KmdVersionReportedWithDevicePresent) {
    if (PCIDevice::enumerate_devices().empty()) {
        GTEST_SKIP() << "No PCI devices found.";
    }
    EXPECT_NE(get_kmd_version(), SemVer(0, 0, 0));
}

TEST(ApiTTDeviceTest, TTDeviceMultipleThreadsIO) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    std::vector<uint32_t> data_write = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

    const uint64_t address_thread0 = SAFE_IO_L1_ADDRESS;
    const uint64_t address_thread1 = address_thread0 + data_write.size() * sizeof(uint32_t);
    constexpr uint32_t num_loops = 1000;

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();
        const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();

        CoreCoord tensix_core = soc_desc.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        std::thread thread0([&]() {
            std::vector<uint32_t> data_read(data_write.size(), 0);
            for (uint32_t loop = 0; loop < num_loops; loop++) {
                tt_device->write_data(
                    data_write.data(), tensix_core, address_thread0, data_write.size() * sizeof(uint32_t));

                tt_device->read_data(
                    data_read.data(), tensix_core, address_thread0, data_read.size() * sizeof(uint32_t));

                ASSERT_EQ(data_write, data_read);

                data_read = std::vector<uint32_t>(data_write.size(), 0);
            }
        });

        std::thread thread1([&]() {
            std::vector<uint32_t> data_read(data_write.size(), 0);
            for (uint32_t loop = 0; loop < num_loops; loop++) {
                tt_device->write_data(
                    data_write.data(), tensix_core, address_thread1, data_write.size() * sizeof(uint32_t));

                tt_device->read_data(
                    data_read.data(), tensix_core, address_thread1, data_read.size() * sizeof(uint32_t));

                ASSERT_EQ(data_write, data_read);

                data_read = std::vector<uint32_t>(data_write.size(), 0);
            }
        });

        thread0.join();
        thread1.join();

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(ApiTTDeviceTest, TestRemoteTTDevice) {
    // The test does large transfers to remote chip, so system memory significantly speeds up the tests.
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(ClusterOptions{}, /*needs_sysmem=*/true);
    // Host memory channels are mapped only while the cluster is started.
    test_utils::safe_test_cluster_start(cluster.get());

    ClusterDescriptor* cluster_desc = cluster->get_cluster_description();

    auto chip_locations = cluster_desc->get_chip_locations();

    constexpr uint32_t buf_size = 1 << 20;
    std::vector<uint8_t> zero_out_buffer(buf_size, 0);

    std::vector<uint8_t> pattern_buf(buf_size);
    for (uint32_t i = 0; i < buf_size; i++) {
        pattern_buf[i] = (uint8_t)(i % 256);
    }

    for (ChipId remote_chip_id : cluster->get_target_remote_device_ids()) {
        TTDevice* remote_tt_device = cluster->get_chip(remote_chip_id)->get_tt_device();

        std::vector<CoreCoord> tensix_cores =
            cluster->get_chip(remote_chip_id)->get_soc_descriptor().get_cores(CoreType::TENSIX);

        for (const CoreCoord& tensix_core : tensix_cores) {
            remote_tt_device->write_data(zero_out_buffer.data(), tensix_core, SAFE_IO_L1_ADDRESS, buf_size);

            // Setting initial value of vector explicitly to 1, to be sure it's not 0 in any case.
            std::vector<uint8_t> readback_buf(buf_size, 1);

            remote_tt_device->read_data(readback_buf.data(), tensix_core, SAFE_IO_L1_ADDRESS, buf_size);

            EXPECT_EQ(zero_out_buffer, readback_buf);

            remote_tt_device->write_data(pattern_buf.data(), tensix_core, SAFE_IO_L1_ADDRESS, buf_size);

            remote_tt_device->read_data(readback_buf.data(), tensix_core, SAFE_IO_L1_ADDRESS, buf_size);

            EXPECT_EQ(pattern_buf, readback_buf);
        }
    }

    cluster->close_device();
}

TEST(ApiTTDeviceTest, RemoteTTDeviceHasNoPcieInterface) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_target_remote_device_ids().empty()) {
        GTEST_SKIP() << "No remote devices found in cluster.";
    }
    for (ChipId remote_chip_id : cluster->get_target_remote_device_ids()) {
        EXPECT_EQ(cluster->get_chip(remote_chip_id)->get_tt_device()->get_pcie_interface(), nullptr);
    }
}

TEST(ApiTTDeviceTest, SystemMemoryAllocatorPinsForItsDevice) {
    if (PCIDevice::enumerate_devices().empty()) {
        GTEST_SKIP() << "No PCI devices found.";
    }
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    for (ChipId chip_id : cluster->get_target_mmio_device_ids()) {
        TTDevice* tt_device = cluster->get_chip(chip_id)->get_tt_device();
        const int communication_id = tt_device->get_communication_device_id();

        SystemMemoryAllocator* allocator = tt_device->get_system_memory_allocator();
        ASSERT_NE(allocator, nullptr);
        EXPECT_EQ(allocator->get_communication_id(), communication_id);

        std::unique_ptr<SystemMemoryBuffer> buffer = allocator->allocate_buffer(4096);
        ASSERT_NE(buffer, nullptr);
        EXPECT_EQ(buffer->get_communication_id(), communication_id);
    }
}

// A remote device reaches the host only through its gateway chip, so it has no host memory of its own.
TEST(ApiTTDeviceTest, RemoteDeviceHasNoSystemMemoryAllocator) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_target_remote_device_ids().empty()) {
        GTEST_SKIP() << "No remote chips in the cluster.";
    }

    for (ChipId chip_id : cluster->get_target_remote_device_ids()) {
        EXPECT_EQ(cluster->get_chip(chip_id)->get_tt_device()->get_system_memory_allocator(), nullptr);
    }
}

// A remote device has no DMA engine of its own, so the bounce-buffer DMA calls carry the transfer as regular IO.
TEST(ApiTTDeviceTest, RemoteDeviceDmaFallsBackToRegularIo) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_target_remote_device_ids().empty()) {
        GTEST_SKIP() << "No remote chips in the cluster.";
    }
    const std::vector<uint8_t> data_write = {1, 2, 3, 4, 5, 6, 7, 8};

    for (ChipId chip_id : cluster->get_target_remote_device_ids()) {
        TTDevice* tt_device = cluster->get_chip(chip_id)->get_tt_device();
        const CoreCoord tensix_core =
            tt_device->get_soc_descriptor().get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        // Cleared first, so the readback cannot pass on data an earlier write left there.
        const std::vector<uint8_t> zeros(data_write.size(), 0);
        tt_device->write_data(zeros.data(), tensix_core, SAFE_IO_L1_ADDRESS, zeros.size());
        tt_device->dma_write(data_write.data(), SAFE_IO_L1_ADDRESS, data_write.size(), tensix_core);
        std::vector<uint8_t> readback(data_write.size());
        tt_device->dma_read(readback.data(), SAFE_IO_L1_ADDRESS, readback.size(), tensix_core);

        EXPECT_EQ(readback, data_write);
    }
}

TEST(ApiTTDeviceTest, RemoteDeviceDmaToCoreRangeFallsBackToRegularIo) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_target_remote_device_ids().empty()) {
        GTEST_SKIP() << "No remote chips in the cluster.";
    }
    const std::vector<uint8_t> data_write = {1, 2, 3, 4, 5, 6, 7, 8};

    for (ChipId chip_id : cluster->get_target_remote_device_ids()) {
        TTDevice* tt_device = cluster->get_chip(chip_id)->get_tt_device();
        const CoreCoord tensix_core =
            tt_device->get_soc_descriptor().get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        // Cleared first, so the readback cannot pass on data an earlier write left there.
        const std::vector<uint8_t> zeros(data_write.size(), 0);
        tt_device->write_data(zeros.data(), tensix_core, SAFE_IO_L1_ADDRESS, zeros.size());
        tt_device->dma_write_to_core_range(
            data_write.data(), SAFE_IO_L1_ADDRESS, data_write.size(), tensix_core, tensix_core);
        std::vector<uint8_t> readback(data_write.size());
        tt_device->read_data(readback.data(), tensix_core, SAFE_IO_L1_ADDRESS, readback.size());

        EXPECT_EQ(readback, data_write);
    }
}

// A remote device has no host mapping into its own address space, so it cannot hand out an I/O window.
TEST(ApiTTDeviceTest, RemoteDeviceCannotCreateIoWindow) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_target_remote_device_ids().empty()) {
        GTEST_SKIP() << "No remote chips in the cluster.";
    }

    for (ChipId chip_id : cluster->get_target_remote_device_ids()) {
        TTDevice* tt_device = cluster->get_chip(chip_id)->get_tt_device();
        const CoreCoord tensix_core =
            tt_device->get_soc_descriptor().get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        EXPECT_THROW(
            tt_device->create_io_window({.core_start = {tensix_core.x, tensix_core.y}, .addr = 0x100}, {.size = 4096}),
            error::UmdException<error::RuntimeError>);
    }
}

TEST(ApiTTDeviceTest, MulticastIO) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    const tt::ARCH arch = get_tt_device_arch(pci_device_ids[0]);

    tt_xy_pair xy_start;
    tt_xy_pair xy_end;

    if (arch == tt::ARCH::WORMHOLE_B0) {
        xy_start = {18, 18};
        xy_end = {21, 21};
    } else if (arch == tt::ARCH::BLACKHOLE) {
        xy_start = {1, 2};
        xy_end = {4, 6};
    }

    std::vector<uint8_t> data_write = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    std::vector<uint8_t> data_read(data_write.size(), 0);

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        for (size_t x = xy_start.x; x <= xy_end.x; x++) {
            for (size_t y = xy_start.y; y <= xy_end.y; y++) {
                tt_xy_pair tensix_core = {x, y};

                std::vector<uint8_t> zeros(data_write.size(), 0);
                tt_device->write_data(zeros.data(), tensix_core, SAFE_IO_L1_ADDRESS, zeros.size());

                std::vector<uint8_t> readback_zeros(zeros.size(), 1);
                tt_device->read_data(readback_zeros.data(), tensix_core, SAFE_IO_L1_ADDRESS, readback_zeros.size());

                EXPECT_EQ(zeros, readback_zeros);
            }
        }

        tt_device->write_to_core_range(data_write.data(), data_write.size(), xy_start, xy_end, SAFE_IO_L1_ADDRESS);

        for (size_t x = xy_start.x; x <= xy_end.x; x++) {
            for (size_t y = xy_start.y; y <= xy_end.y; y++) {
                tt_xy_pair tensix_core = {x, y};

                std::vector<uint8_t> readback(data_write.size());
                tt_device->read_data(readback.data(), tensix_core, SAFE_IO_L1_ADDRESS, readback.size());

                EXPECT_EQ(data_write, readback);
            }
        }

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(ApiTTDeviceTest, BroadcastIO) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    std::vector<uint32_t> data_write = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();
        const std::vector<CoreCoord> tensix_cores = soc_desc.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);

        // Zero out all tensix cores before broadcasting.
        std::vector<uint32_t> zeros(data_write.size(), 0);
        for (const CoreCoord& core : tensix_cores) {
            tt_device->write_data(zeros.data(), core, SAFE_IO_L1_ADDRESS, zeros.size() * sizeof(uint32_t));
        }

        // Verify zeros landed.
        for (const CoreCoord& core : tensix_cores) {
            std::vector<uint32_t> readback(data_write.size(), 1);
            tt_device->read_data(readback.data(), core, SAFE_IO_L1_ADDRESS, readback.size() * sizeof(uint32_t));
            ASSERT_EQ(zeros, readback) << "Core " << core.str() << " on chip " << pci_device_id
                                       << " should have been zeroed before the broadcast write.";
        }

        tt_device->write_to_core_range(data_write.data(), data_write.size() * sizeof(uint32_t), SAFE_IO_L1_ADDRESS);

        // All tensix cores should now have the broadcast data.
        for (const CoreCoord& core : tensix_cores) {
            std::vector<uint32_t> readback(data_write.size());
            tt_device->read_data(readback.data(), core, SAFE_IO_L1_ADDRESS, readback.size() * sizeof(uint32_t));
            ASSERT_EQ(data_write, readback) << "Core " << core.str() << " on chip " << pci_device_id
                                            << " should have received the broadcast write.";
        }

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(ApiTTDeviceTest, ValuesBeforeInit) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);

        // These methods should work without initialization.
        EXPECT_NO_THROW(tt_device->get_arch());
        EXPECT_NO_THROW(tt_device->get_architecture_implementation());
        EXPECT_NO_THROW(tt_device->get_min_clock_freq());
        EXPECT_NO_THROW(tt_device->is_remote());
        EXPECT_NO_THROW(tt_device->get_refclk_counter());
        EXPECT_NO_THROW(tt_device->get_communication_device_id());
        EXPECT_NO_THROW(tt_device->get_communication_device_type());
        // A PCIe device is reached over neither of these transports.
        EXPECT_EQ(tt_device->get_jtag_interface(), nullptr);
        EXPECT_EQ(tt_device->get_remote_interface(), nullptr);

        using err = error::UmdException<error::UninitializedDeviceError>;
        EXPECT_THROW(tt_device->get_chip_info(), err);
        EXPECT_THROW(tt_device->get_soc_descriptor(), err);

        // Firmware components come up with init_device(); until then the device has none to report from.
        EXPECT_EQ(tt_device->get_firmware_telemetry_reader(), nullptr);
        EXPECT_EQ(tt_device->get_firmware_info_provider(), nullptr);
        EXPECT_EQ(tt_device->get_board_id(), 0);
        EXPECT_EQ(tt_device->get_board_type(), BoardType::CUSTOM_BOARD);
        EXPECT_EQ(tt_device->get_asic_location(), 0);
        EXPECT_EQ(tt_device->get_asic_temperature(), 0.0);
        EXPECT_EQ(tt_device->get_clock_freq(), 0);
        EXPECT_EQ(tt_device->get_max_clock_freq(), 0);
        EXPECT_EQ(tt_device->get_firmware_version(), FirmwareBundleVersion{});

        // Initialize device.
        ASSERT_NO_THROW(tt_device->init_device());

        // These methods should work only after successful initialization.
        EXPECT_NO_THROW(tt_device->get_chip_info());
        EXPECT_NO_THROW(tt_device->get_soc_descriptor());
        EXPECT_NE(tt_device->get_firmware_telemetry_reader(), nullptr);
        EXPECT_NE(tt_device->get_firmware_info_provider(), nullptr);
        EXPECT_NO_THROW(tt_device->get_board_id());
        EXPECT_NO_THROW(tt_device->get_board_type());
        EXPECT_NO_THROW(tt_device->get_asic_location());
        EXPECT_NO_THROW(tt_device->get_asic_temperature());
        EXPECT_NO_THROW(tt_device->get_clock_freq());
        EXPECT_NO_THROW(tt_device->get_max_clock_freq());
        EXPECT_NO_THROW(tt_device->get_firmware_version());
    }
}

TEST(ApiTTDeviceTest, UninitializedIO) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        CoreCoord tensix_core = tt_device->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).at(0);
        xy_pair tensix_core_xy =
            tt_device->get_soc_descriptor().translate_chip_coord_to_translated(tensix_core, get_selected_noc_id());
        tt_device.reset();

        tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        using err = error::UmdException<error::UnresolvableCoordinateError>;

        constexpr uint32_t value = 0xAABB;
        constexpr uint32_t bad_value = 0xCCDD;
        EXPECT_NO_THROW(tt_device->write_data(&value, tensix_core_xy, SAFE_IO_L1_ADDRESS, sizeof value));
        EXPECT_THROW(tt_device->write_data(&bad_value, tensix_core, SAFE_IO_L1_ADDRESS, sizeof bad_value), err);
        uint32_t readback = 0;
        EXPECT_NO_THROW(tt_device->read_data(&readback, tensix_core_xy, SAFE_IO_L1_ADDRESS, sizeof value));
        EXPECT_THROW(tt_device->read_data(&readback, tensix_core, SAFE_IO_L1_ADDRESS, sizeof value), err);
        EXPECT_EQ(value, readback);
    }
}

// Initialized devices whose firmware reports DRAM training status: Wormhole and Blackhole only.
static std::vector<std::unique_ptr<TTDevice>> create_dram_training_devices() {
    std::vector<std::unique_ptr<TTDevice>> tt_devices;
    for (int device_id : enumerate_tt_devices()) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(device_id);
        if (tt_device->get_arch() != tt::ARCH::WORMHOLE_B0 && tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            continue;
        }
        tt_device->init_device();
        tt_devices.push_back(std::move(tt_device));
    }
    return tt_devices;
}

TEST(ApiTTDeviceTest, WaitDramChannelTrainingSucceedsOnUnharvestedChannels) {
    std::vector<std::unique_ptr<TTDevice>> tt_devices = create_dram_training_devices();
    if (tt_devices.empty()) {
        GTEST_SKIP() << "No Wormhole or Blackhole device found.";
    }

    for (const std::unique_ptr<TTDevice>& tt_device : tt_devices) {
        const size_t dram_harvesting_mask = tt_device->get_soc_descriptor().get_harvesting_masks().dram_harvesting_mask;
        const uint32_t num_dram_channels = tt_device->get_architecture_implementation()->get_dram_banks_number();
        for (uint32_t dram_channel = 0; dram_channel < num_dram_channels; dram_channel++) {
            // A harvested channel never finishes training, so waiting on it would only run to the timeout.
            if (dram_harvesting_mask & (size_t{1} << dram_channel)) {
                continue;
            }
            EXPECT_TRUE(tt_device->wait_dram_channel_training(dram_channel)) << "DRAM channel " << dram_channel;
        }
    }
}

TEST(ApiTTDeviceTest, WaitDramChannelTrainingInvalidChannelThrows) {
    std::vector<std::unique_ptr<TTDevice>> tt_devices = create_dram_training_devices();
    if (tt_devices.empty()) {
        GTEST_SKIP() << "No Wormhole or Blackhole device found.";
    }

    for (const std::unique_ptr<TTDevice>& tt_device : tt_devices) {
        const uint32_t first_invalid_channel = tt_device->get_architecture_implementation()->get_dram_banks_number();
        EXPECT_THROW(
            tt_device->wait_dram_channel_training(first_invalid_channel), error::UmdException<error::RuntimeError>);
    }
}

class ApiTTDeviceUnsupportedTypeTest : public ::testing::TestWithParam<IODeviceType> {};

TEST_P(ApiTTDeviceUnsupportedTypeTest, CreateRejectsDeviceType) {
    EXPECT_THROW(TTDevice::create(0, GetParam()), error::UmdException<error::RuntimeError>);
}

INSTANTIATE_TEST_SUITE_P(
    UnsupportedTypes,
    ApiTTDeviceUnsupportedTypeTest,
    ::testing::Values(IODeviceType::AXI, IODeviceType::UNDEFINED),
    [](const ::testing::TestParamInfo<IODeviceType>& info) { return DeviceTypeToString.at(info.param); });
