cmake_minimum_required(VERSION 3.25)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)
set(CMAKE_POSITION_INDEPENDENT_CODE ON) # This also impacts dependencies brought in through CPM
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # Generate compile_commands.json for IDEs and tools

# Read version from VERSION file (may include prerelease suffix, e.g. 0.9.3-rc1)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" TT_UMD_VERSION_FULL)
string(STRIP "${TT_UMD_VERSION_FULL}" TT_UMD_VERSION_FULL)
# CMake project() VERSION only accepts major.minor.patch[.tweak]; strip any -suffix for it
string(FIND "${TT_UMD_VERSION_FULL}" "-" _dash_idx)
if(_dash_idx GREATER_EQUAL 0)
    string(SUBSTRING "${TT_UMD_VERSION_FULL}" 0 ${_dash_idx} TT_UMD_VERSION_CMAKE)
else()
    set(TT_UMD_VERSION_CMAKE "${TT_UMD_VERSION_FULL}")
endif()

project(
    umd
    VERSION ${TT_UMD_VERSION_CMAKE}
    DESCRIPTION "Tenstorrent User Mode Driver"
    HOMEPAGE_URL "https://github.com/tenstorrent/tt-umd"
    LANGUAGES
        C
        CXX
)

message(STATUS "CMake version: ${CMAKE_VERSION}")

list(PREPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

include(GNUInstallDirs)
set(MASTER_PROJECT OFF)
if(PROJECT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(MASTER_PROJECT ON)
endif()

if(MASTER_PROJECT)
    message(STATUS "UMD: Building as master project")
    if(NOT CMAKE_BUILD_TYPE)
        message(STATUS "Setting build type to 'Release' as none was specified.")
        set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Release build is the default" FORCE)
    endif()

    include(sanitizers)
    include(sccache)
endif()

option(TT_UMD_BUILD_TESTS "Enables build of tt-umd tests" OFF)
option(TT_UMD_BUILD_MICROBENCHMARKS "Enables build of tt-umd microbenchmarks" OFF)
option(TT_UMD_BUILD_SIMULATION "Enables build of tt-umd simulation harnessing" OFF)
option(TT_UMD_BUILD_PYTHON "Enables build of tt-umd python bindings" OFF)
option(TT_UMD_BUILD_TOOLS "Enables build of tt-umd tools" ON)
option(TT_UMD_BUILD_EXAMPLES "Enables build of tt-umd examples" OFF)
# The RDMA dma-buf test and example need libibverbs and RDMA hardware, so they are opt-in rather
# than auto-detected: with this ON, missing or too-old libibverbs is a configure error rather than
# a silent skip, so a host that cannot build them says so instead of quietly producing nothing.
option(TT_UMD_BUILD_RDMA "Enables build of the RDMA dma-buf test and example (requires libibverbs)" OFF)
option(
    TT_UMD_BUILD_ALL
    "Enables build of all tt-umd components (tests, simulation, python, microbenchmarks, tools, examples)"
    OFF
)
# The Grendel endpoint transports speak to the emulator AXI command server and to JTAG2AXI through
# chippy, which is not publicly available and needs C++20 with libstdc++ 13 or newer. Everything else
# about Grendel chiplet packages builds without it. See cmake/grendel_jtag.cmake.
option(TT_UMD_BUILD_GRENDEL_JTAG "Enables the chippy-backed Grendel endpoint transports (emulator AXI, JTAG)" OFF)
option(TT_UMD_BUILD_STATIC "Enables build of tt-umd as a static library" OFF)
option(TT_UMD_ENABLE_TRACY "Enable Tracy profiling support" OFF)
option(TT_UMD_BUILD_EMULE "Enable software emulation chip (SWEmuleChip)" OFF)
set(TT_EMULE_PATH "" CACHE PATH "Local path to tt-emule source (overrides CPM fetch from GitHub)")

if(TT_UMD_BUILD_EMULE AND TT_EMULE_PATH)
    if(NOT EXISTS "${TT_EMULE_PATH}")
        message(FATAL_ERROR "TT_EMULE_PATH is set to '${TT_EMULE_PATH}', but the directory does not exist.")
    endif()
    set(CPM_tt_emule_SOURCE "${TT_EMULE_PATH}")
endif()

if(TT_UMD_BUILD_EMULE AND CPM_LOCAL_PACKAGES_ONLY AND NOT TT_EMULE_PATH)
    message(
        FATAL_ERROR
        "CPM_LOCAL_PACKAGES_ONLY is ON and TT_UMD_BUILD_EMULE is ON, but TT_EMULE_PATH is not set. "
        "Please provide the path to the tt-emule source via -DTT_EMULE_PATH=<path>."
    )
endif()

# Prevent installation when building static libraries
# This check must be early to fail before third-party dependencies are installed
if(TT_UMD_BUILD_STATIC)
    install(
        CODE
            "message(FATAL_ERROR \"Installation not supported when TT_UMD_BUILD_STATIC=ON. Static libraries are meant for internal linking only, not for installation.\")"
    )
endif()

# If BUILD_ALL is enabled, enable all individual build options
if(TT_UMD_BUILD_ALL)
    set(TT_UMD_BUILD_TESTS ON CACHE BOOL "Enabled by TT_UMD_BUILD_ALL" FORCE)
    set(TT_UMD_BUILD_SIMULATION ON CACHE BOOL "Enabled by TT_UMD_BUILD_ALL" FORCE)
    set(TT_UMD_BUILD_PYTHON ON CACHE BOOL "Enabled by TT_UMD_BUILD_ALL" FORCE)
    set(TT_UMD_BUILD_TOOLS ON CACHE BOOL "Enabled by TT_UMD_BUILD_ALL" FORCE)
    set(TT_UMD_BUILD_EXAMPLES ON CACHE BOOL "Enabled by TT_UMD_BUILD_ALL" FORCE)
    set(TT_UMD_BUILD_MICROBENCHMARKS ON CACHE BOOL "Enabled by TT_UMD_BUILD_ALL" FORCE)
endif()

# Control compile time logging
if(NOT DEFINED TT_UMD_ENABLE_LOGGING)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(_default_enable_logging ON)
    else()
        set(_default_enable_logging OFF)
    endif()
endif()
option(TT_UMD_ENABLE_LOGGING "Enables inclusion of log_trace and log_debug into the binary." ${_default_enable_logging})
if(TT_UMD_ENABLE_LOGGING)
    add_compile_definitions(SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE)
endif()

add_subdirectory(third_party)

option(TT_UMD_ENABLE_UNITY_BUILD "Batch UMD sources into unity translation units" OFF)
set(TT_UMD_UNITY_BUILD_BATCH_SIZE "16" CACHE STRING "Number of sources per unity translation unit")
if(TT_UMD_ENABLE_UNITY_BUILD)
    set(CMAKE_UNITY_BUILD ON)
    set(CMAKE_UNITY_BUILD_BATCH_SIZE "${TT_UMD_UNITY_BUILD_BATCH_SIZE}")
endif()

# Create a target that aggregates all generated files needed for code analysis.
# Subdirectories can add dependencies to this target as needed.
add_custom_target(umd_all_generated_files)

# Configure clang-tidy AFTER third_party so dependencies are not linted
option(TT_UMD_ENABLE_CLANG_TIDY "Enable clang-tidy checks during the build" ON)
if(TT_UMD_ENABLE_CLANG_TIDY)
    # The clang-tidy version CI checks .clang-tidy against; preferred over the unversioned one.
    set(tt_umd_clang_tidy_version 20)
    find_program(
        CLANG_TIDY_EXE
        NAMES
            clang-tidy-${tt_umd_clang_tidy_version}
            clang-tidy
    )
    if(CLANG_TIDY_EXE)
        execute_process(
            COMMAND
                ${CLANG_TIDY_EXE} --version
            OUTPUT_VARIABLE clang_tidy_version_output
        )
        # .clang-tidy enables all checks, so checks added in newer versions fail the build.
        if(clang_tidy_version_output MATCHES "version ([0-9]+)" AND CMAKE_MATCH_1 GREATER tt_umd_clang_tidy_version)
            message(
                WARNING
                "clang-tidy ${CMAKE_MATCH_1} is newer than ${tt_umd_clang_tidy_version}; point CLANG_TIDY_EXE at clang-tidy-${tt_umd_clang_tidy_version} or set TT_UMD_ENABLE_CLANG_TIDY=OFF."
            )
        endif()
    endif()
    # These flags are needed because clang-tidy might reference warning options in
    # .clang-tidy config file that aren't supported by your actual compiler
    # version, and without these flags the build would fail with "unknown warning
    # option" errors. The flags essentially tell the compiler to ignore unsupported
    # warning flags instead of treating them as fatal errors.
    if(CLANG_TIDY_EXE)
        set(CMAKE_CXX_CLANG_TIDY
            "${CLANG_TIDY_EXE};--config-file=${CMAKE_CURRENT_SOURCE_DIR}/.clang-tidy;--extra-arg=-Wno-unknown-warning-option;--extra-arg=-Wno-error=unknown-warning-option"
        )
        set(CMAKE_C_CLANG_TIDY
            "${CLANG_TIDY_EXE};--config-file=${CMAKE_CURRENT_SOURCE_DIR}/.clang-tidy;--extra-arg=-Wno-unknown-warning-option;--extra-arg=-Wno-error=unknown-warning-option"
        )
    endif()
endif()

# Enable all warnings and treat them as errors
if(NOT DEFINED CMAKE_COMPILE_WARNING_AS_ERROR)
    set(CMAKE_COMPILE_WARNING_AS_ERROR ON)
endif()

set(TT_X86_MARCH "x86-64-v3" CACHE STRING "x86_64 architecture passed to -march")

add_compile_options(
    "$<$<STREQUAL:${CMAKE_SYSTEM_PROCESSOR},x86_64>:-march=${TT_X86_MARCH}>"
    -Wall
    -Wno-sign-compare
    -Wconversion
    # Clang's -Wconversion also covers signedness changes; like -Wno-sign-compare, signedness is not enforced.
    -Wno-sign-conversion
)

# Fixed this warning on clang, but not yet gcc
add_compile_options("$<$<NOT:$<CXX_COMPILER_ID:Clang>>:-Wno-unused-but-set-variable>")

# Conditionally add -Wno-maybe-uninitialized for GCC
# If this is left enabled it produces a hard to track down issue in stimulus_generators.hpp with ConstrainedTemplateTemplateGenerator
# TODO: Fix the issue and re-enable this warning
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    add_compile_options(-Wno-maybe-uninitialized)
    add_compile_options(-Wno-nonnull)
endif()

# rbp must stay a frame pointer: a profiler walking call chains makes the kernel read through it (tt-umd#3594).
add_compile_options(-fno-omit-frame-pointer)

add_subdirectory(tt-kmd-lib)
add_subdirectory(tt-umd-utils)
add_subdirectory(tt-umd)
add_subdirectory(tt-umd-workload)
if(TT_UMD_BUILD_PYTHON)
    add_subdirectory(nanobind)
endif()
if(TT_UMD_BUILD_TOOLS)
    add_subdirectory(tools)
endif()

# Locate and version-check libibverbs once, for both the RDMA test and the RDMA example.
if(TT_UMD_BUILD_RDMA)
    include(${PROJECT_SOURCE_DIR}/cmake/ibverbs.cmake)
endif()

if(TT_UMD_BUILD_MICROBENCHMARKS)
    add_subdirectory(microbenchmarks)
endif()

if(TT_UMD_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(TT_UMD_BUILD_TESTS)
    add_subdirectory(tests)
    # Adds tests to the binaries defined in tests/, so it has to come after it.
    add_subdirectory(tt-umd-workload/tests)
endif(TT_UMD_BUILD_TESTS)

include(packaging)

# Print the effective value of every UMD option at the end of configuration.
# Values come from the cache, so this reflects what is actually used for this
# build, including values inherited from a previous configure of the same dir.
# Listed explicitly (rather than filtered by prefix) so that when UMD is part of
# a larger build we only print options we own, not unrelated cache variables.
set(_umd_summary_vars
    CMAKE_BUILD_TYPE
    TT_EMULE_PATH
    TT_UMD_BUILD_ALL
    TT_UMD_BUILD_EMULE
    TT_UMD_BUILD_EXAMPLES
    TT_UMD_BUILD_GRENDEL_JTAG
    TT_UMD_BUILD_PIP
    TT_UMD_BUILD_PYTHON
    TT_UMD_BUILD_SIMULATION
    TT_UMD_BUILD_STATIC
    TT_UMD_BUILD_TESTS
    TT_UMD_BUILD_TOOLS
    TT_UMD_BUILD_MICROBENCHMARKS
    TT_UMD_ENABLE_CLANG_TIDY
    TT_UMD_ENABLE_LOGGING
    TT_UMD_ENABLE_TRACY
    TT_UMD_ENABLE_UNITY_BUILD
    TT_UMD_UNITY_BUILD_BATCH_SIZE
)
message(STATUS "")
message(STATUS "==================== UMD configuration summary ====================")
foreach(_var IN LISTS _umd_summary_vars)
    message(STATUS "  ${_var} = ${${_var}}")
endforeach()
message(STATUS "===================================================================")
