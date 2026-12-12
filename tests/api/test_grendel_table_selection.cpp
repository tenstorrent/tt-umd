// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The address table a Grendel device model resolves through, chosen from the descriptor's `package`
// and the transport. No device or transport is needed.

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/coordinates/att/configs/grendel_qsr1_att_map.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt_device_model/grendel_table_selection.hpp"

using namespace tt::umd;

// Named, not anonymous: a unity build merges the anonymous namespaces of a batch.
namespace grendel_table_selection_test {

const std::vector<std::string> PACKAGE_DESCRIPTORS = {"mimir_1x1.yaml", "mimir_2x_package.yaml", "mmk.yaml"};

// The message of the error select_address_table raises, or an empty string when it raises none.
std::string selection_error(const SocArchDescriptor& descriptor, IODeviceType transport) {
    try {
        select_address_table(descriptor, transport);
    } catch (const std::runtime_error& error) {
        return error.what();
    }
    return "";
}

void expect_contains(const std::string& message, const std::string& part) {
    EXPECT_NE(message.find(part), std::string::npos) << "expected '" << part << "' in: " << message;
}

TEST(GrendelTableSelection, NoPackageOnTheKernelDriverUsesTheQsr1Map) {
    const SocArchDescriptor built_in(tt::ARCH::QUASAR);
    const SocArchDescriptor from_file(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml"));
    ASSERT_FALSE(built_in.get_package_name().has_value());
    ASSERT_FALSE(from_file.get_package_name().has_value());

    EXPECT_EQ(&select_address_table(built_in, IODeviceType::PCIe), &att::GRENDEL_QSR1_MAP);
    EXPECT_EQ(&select_address_table(from_file, IODeviceType::PCIe), &att::GRENDEL_QSR1_MAP);
}

TEST(GrendelTableSelection, ChipletPackageOnEmuAxiOrJtagUsesTheChipletLocalTable) {
    for (const std::string& file : PACKAGE_DESCRIPTORS) {
        const SocArchDescriptor descriptor(test_utils::get_soc_desc_path(file));
        EXPECT_EQ(&select_address_table(descriptor, IODeviceType::AXI), &att::GRENDEL_CHIPLET_LOCAL_MAP) << file;
        EXPECT_EQ(&select_address_table(descriptor, IODeviceType::JTAG), &att::GRENDEL_CHIPLET_LOCAL_MAP) << file;
    }
}

TEST(GrendelTableSelection, ChipletPackageOnTheKernelDriverIsNotSupportedYet) {
    for (const std::string& file : PACKAGE_DESCRIPTORS) {
        const SocArchDescriptor descriptor(test_utils::get_soc_desc_path(file));
        const std::string message = selection_error(descriptor, IODeviceType::PCIe);
        ASSERT_FALSE(message.empty()) << file;
        expect_contains(message, "not supported yet");
        expect_contains(message, "'" + *descriptor.get_package_name() + "'");
        expect_contains(message, "kernel driver (PCIe)");
    }
}

TEST(GrendelTableSelection, NoPackageOnEmuAxiOrJtagIsNotSupportedYet) {
    const SocArchDescriptor descriptor(tt::ARCH::QUASAR);
    for (const auto& [transport, name] : std::vector<std::pair<IODeviceType, std::string>>{
             {IODeviceType::AXI, "emu_axi (AXI)"}, {IODeviceType::JTAG, "JTAG"}}) {
        const std::string message = selection_error(descriptor, transport);
        ASSERT_FALSE(message.empty()) << name;
        expect_contains(message, "not supported yet");
        expect_contains(message, "without `package`");
        expect_contains(message, name);
    }
}

TEST(GrendelTableSelection, UndefinedTransportIsRefused) {
    const SocArchDescriptor plain(tt::ARCH::QUASAR);
    const SocArchDescriptor package(test_utils::get_soc_desc_path("mmk.yaml"));
    EXPECT_THROW(select_address_table(plain, IODeviceType::UNDEFINED), std::runtime_error);
    EXPECT_THROW(select_address_table(package, IODeviceType::UNDEFINED), std::runtime_error);
}

}  // namespace grendel_table_selection_test
