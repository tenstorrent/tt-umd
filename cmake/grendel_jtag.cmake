# chippy for the Grendel endpoint transports (TT_UMD_BUILD_GRENDEL_JTAG).
#
# Defines `umd_grendel_jtag`, the target the chippy-backed bus transports link against. Included
# only when the option is ON.
#
# chippy is a C++20 codebase whose lib/CMakeLists.txt selects a compiler and defines dependency
# targets (yaml-cpp, lz4) that would collide with tt-umd's, so it is never add_subdirectory()'d. It is
# consumed as a prebuilt tree: CHIPPY_SOURCE_DIR (repository root) and CHIPPY_BUILD_DIR (a build of
# its lib/ directory). The static libraries and headers are imported; nothing is fetched or rebuilt.
#
# The import follows chippy's build-tree layout (library set, paths, include directories), so it has
# to be updated when chippy moves a target.

set(CHIPPY_SOURCE_DIR "" CACHE PATH "chippy repository root (the directory that contains lib/)")
set(CHIPPY_BUILD_DIR "" CACHE PATH "Build directory of chippy's lib/ holding its static libraries")

if(CHIPPY_SOURCE_DIR STREQUAL "" OR CHIPPY_BUILD_DIR STREQUAL "")
    message(
        FATAL_ERROR
        "TT_UMD_BUILD_GRENDEL_JTAG=ON needs a prebuilt chippy: set CHIPPY_SOURCE_DIR (repository root) "
        "and CHIPPY_BUILD_DIR (a build of its lib/ directory)."
    )
endif()

get_filename_component(_chippy_source "${CHIPPY_SOURCE_DIR}" ABSOLUTE)
get_filename_component(_chippy_build "${CHIPPY_BUILD_DIR}" ABSOLUTE)
set(_chippy_lib_src "${_chippy_source}/lib")
if(NOT EXISTS "${_chippy_lib_src}/CMakeLists.txt")
    message(FATAL_ERROR "CHIPPY_SOURCE_DIR=${_chippy_source} does not contain lib/CMakeLists.txt.")
endif()

# The link closure of the transports tt-umd uses. Paths follow the lib/ subdirectories, except
# transport_interface, which is declared in transport/CMakeLists.txt and lands in transport/.
set(_chippy_libs
    transport/emu_axi_transport/libemu_axi_transport.a
    transport/jtag2axi_transport/jtag2axi_v2_transport/libjtag2axi_v2_transport.a
    transport/jtag2axi_transport/jtag2axi_v1_transport/libjtag2axi_v1_transport.a
    transport/jtag2axi_transport/jtag2axi_transport_interface/libjtag2axi_transport_interface.a
    transport/libtransport_interface.a
    common/logging/liblogging.a
    common/utils/libutils.a
)
list(TRANSFORM _chippy_libs PREPEND "${_chippy_build}/")
foreach(_chippy_lib IN LISTS _chippy_libs)
    if(NOT EXISTS "${_chippy_lib}")
        message(
            FATAL_ERROR
            "Prebuilt chippy is missing ${_chippy_lib}. "
            "With GCC 13 or newer, from the chippy checkout at CHIPPY_SOURCE_DIR:\n"
            "  cmake -S lib -B <CHIPPY_BUILD_DIR> -DCMAKE_BUILD_TYPE=Release "
            "-DCHIPPY_BUILD_UNIT_TESTS=OFF -DBUILD_EXCLUDE_JLINK=TRUE "
            "-DCMAKE_POSITION_INDEPENDENT_CODE=ON\n"
            "  cmake --build <CHIPPY_BUILD_DIR> --target grendel"
        )
    endif()
endforeach()

add_library(umd_grendel_jtag INTERFACE)
# SYSTEM, so that chippy's headers are not held to tt-umd's warnings and clang-tidy checks. chippy
# includes its headers by bare name, so every directory that holds one is listed.
target_include_directories(
    umd_grendel_jtag
    SYSTEM
    INTERFACE
        ${_chippy_lib_src}/transport/transport_interface
        ${_chippy_lib_src}/transport/transport_utils
        ${_chippy_lib_src}/transport/emu_axi_transport
        ${_chippy_lib_src}/transport/jtag2axi_transport/jtag2axi_transport_interface
        ${_chippy_lib_src}/transport/jtag2axi_transport/jtag2axi_v1_transport
        ${_chippy_lib_src}/transport/jtag2axi_transport/jtag2axi_v2_transport
        ${_chippy_lib_src}/common/logging
)
# chippy's static libraries refer to each other and carry no link-order information.
#
# Limit: chippy's logging library replaces spdlog's process-wide default logger with its own the
# first time chippy logs, which the JTAG2AXI transports do on an access error or a busy timeout.
target_link_libraries(
    umd_grendel_jtag
    INTERFACE
        -Wl,--start-group
        ${_chippy_libs}
        -Wl,--end-group
)
message(STATUS "Grendel endpoint transports: using prebuilt chippy from ${_chippy_build}")
