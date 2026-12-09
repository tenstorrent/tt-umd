// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/unique_ptr.h>

#include "tt-umd/chip_helpers/silicon_sysmem_manager.hpp"
#include "tt-umd/chip_helpers/sysmem_buffer.hpp"
#include "tt-umd/tt_device/tt_device.hpp"

namespace nb = nanobind;
// Releases Python's Global Interpreter Lock (GIL) for the duration of the C++ call,
// allowing other Python threads to run in parallel while this binding executes. Pass
// release_gil() as a call guard to nb::class_::def() on methods that don't touch the
// Python interpreter (e.g. blocking device I/O), so callers can drive UMD concurrently
// from multiple Python threads. Inside lambdas that need to keep the GIL for argument
// marshalling, use a scoped nb::gil_scoped_release release; block around the native
// call instead.
using release_gil = nb::call_guard<nb::gil_scoped_release>;

using namespace tt::umd;

// Python's buffer protocol: memoryview(buffer) reads and writes the buffer's memory in place, and keeps the
// buffer alive.
static int sysmem_buffer_getbuffer(PyObject *exporter, Py_buffer *view, int flags) {
    SysmemBuffer *self = nb::inst_ptr<SysmemBuffer>(exporter);
    return PyBuffer_FillInfo(view, exporter, self->get_va(), static_cast<Py_ssize_t>(self->get_size()), 0, flags);
}

static PyType_Slot sysmem_buffer_slots[] = {
    {Py_bf_getbuffer, reinterpret_cast<void *>(sysmem_buffer_getbuffer)}, {0, nullptr}};

void bind_sysmem(nb::module_ &m) {
    nb::class_<SysmemBuffer>(
        m,
        "SysmemBuffer",
        nb::type_slots(sysmem_buffer_slots),
        "Host memory that the device can reach. It is released when the object is destroyed. Buffers are created "
        "by SiliconSysmemManager.allocate_buffer(). memoryview(buffer) gives its memory without a copy.")
        .def("get_size", &SysmemBuffer::get_size, "Size of the buffer in bytes.")
        .def(
            "get_noc_address",
            &SysmemBuffer::get_noc_address,
            "Address on the PCIe tile at which every tile reaches the start of the buffer over the NOC, or None if "
            "the buffer was not bound to the NOC.")
        .def(
            "write_to_sysmem",
            [](SysmemBuffer &self, nb::bytes data, size_t offset) {
                const char *source = data.c_str();
                size_t size = data.size();
                {
                    nb::gil_scoped_release release;
                    self.write_to_sysmem(source, size, offset);
                }
            },
            nb::arg("data"),
            nb::arg("offset") = 0,
            "Copies data into the buffer at offset. The device is not involved.")
        .def(
            "read_from_sysmem",
            [](SysmemBuffer &self, size_t size, size_t offset) {
                // A bytearray is filled in place, so the bytes are copied once.
                nb::bytearray data;
                data.resize(size);
                void *destination = data.data();
                {
                    nb::gil_scoped_release release;
                    self.read_from_sysmem(destination, size, offset);
                }
                return data;
            },
            nb::arg("size"),
            nb::arg("offset") = 0,
            "Returns a copy of size bytes of the buffer at offset. The device is not involved.");

    nb::class_<SiliconSysmemManager>(
        m, "SiliconSysmemManager", "Creates host memory buffers that a local PCIe device can reach.")
        .def(
            nb::init<TTDevice *, uint32_t>(),
            nb::arg("tt_device"),
            nb::arg("num_host_mem_channels") = 0,
            nb::keep_alive<1, 2>(),
            release_gil(),
            "num_host_mem_channels is the number of 1 GiB host memory channels to set up for a workload; buffers "
            "from allocate_buffer need none.")
        .def(
            "allocate_buffer",
            &SiliconSysmemManager::allocate_buffer,
            nb::arg("size"),
            nb::arg("bind_to_noc") = false,
            nb::keep_alive<0, 1>(),
            release_gil(),
            "Allocates host memory, pins it and maps it for the device. With bind_to_noc every tile can reach it "
            "over the NOC, at SysmemBuffer.get_noc_address() on the PCIe tile; otherwise only the PCIe tile can.");
}
