cmake_minimum_required(VERSION 3.20)
# 12.0: the Xcode 27 build system refuses 11.0 (its supported range starts at
# 12.0), so it is the lowest target both the Xcode generator and the Command
# Line Tools build on both universal slices. Set before project(); -D overrides.
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum supported macOS version" FORCE)
endif()
# CMake's VERSION holds numbers only, so it is the 1.9.0 of v1.9.0;
# the release label, prerelease included, is ROCKETNET_VERSION_STRING below,
# read from sdk/rocketnet.h, and the installed package carries both.
project(rocketnet VERSION 1.9.0 LANGUAGES C CXX)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/sdk/rocketnet.h" ROCKETNET_VERSION_FULL_LINE
    REGEX "^ *#define ROCKETNET_VERSION_FULL +\"v[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z][0-9A-Za-z.-]*)?\"$")
list(LENGTH ROCKETNET_VERSION_FULL_LINE ROCKETNET_VERSION_FULL_COUNT)
if(NOT ROCKETNET_VERSION_FULL_COUNT EQUAL 1)
    message(FATAL_ERROR "Expected one shipping ROCKETNET_VERSION_FULL label beginning with v")
endif()
string(REGEX REPLACE ".*\"([^\"]+)\"$" "\\1" ROCKETNET_VERSION_STRING "${ROCKETNET_VERSION_FULL_LINE}")
string(REGEX REPLACE "^v([0-9]+\\.[0-9]+\\.[0-9]+).*" "\\1" ROCKETNET_VERSION_NUMERIC "${ROCKETNET_VERSION_STRING}")
string(REGEX REPLACE "^v[0-9]+\\.[0-9]+\\.[0-9]+-?" "" ROCKETNET_VERSION_PRERELEASE "${ROCKETNET_VERSION_STRING}")
if(NOT ROCKETNET_VERSION_NUMERIC STREQUAL PROJECT_VERSION)
    message(FATAL_ERROR "sdk/rocketnet.h ROCKETNET_VERSION_FULL \"${ROCKETNET_VERSION_STRING}\" "
        "does not match project VERSION ${PROJECT_VERSION}")
endif()
if(MSVC)
    # /MP compiles a project's sources in parallel; without it MSVC compiles
    # one file at a time inside each project, and the Windows CI build took
    # 121-154 s of its 3-minute bound
    add_compile_options(/utf-8 /MP)
endif()
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(CheckCCompilerFlag)
include(CheckCXXCompilerFlag)
include(CheckLinkerFlag)

# Defaults preserve the checkout's make workflow; embedded consumers build only libraries.
set(ROCKETNET_TOP_LEVEL OFF)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(ROCKETNET_TOP_LEVEL ON)
endif()
option(ROCKETNET_USE_SYSTEM_SODIUM "Use an external libsodium instead of the pinned two-file vendor" OFF)
set(ROCKETNET_AWS_LC_DIR "" CACHE PATH "An AWS-LC source tree, whose arm64 assembly then seals packets (arm64 Linux and Apple only)")
option(ROCKETNET_HARDEN "Enable hardening flags for optimized builds (Release, RelWithDebInfo, MinSizeRel)" ON)
option(ROCKETNET_BUILD_SHARED "Build the shared libraries (rocketnet_shared and rocketnet_shared_dev)" ON)
option(ROCKETNET_BUILD_DEV_LIBRARIES "Build the build-tree development libraries (rocketnet_dev and rocketnet_shared_dev)" ON)
option(ROCKETNET_FIXED_POINT "Use Q32.32 seconds and Q48.16 rates throughout the SDK" OFF)
option(ROCKETNET_BUILD_BROWSER_ECHO "Build the native browser echo fixture" OFF)
option(ROCKETNET_BUILD_GATEWAY "Build the browser gateway's core and its tests (gateway/README.md, Linux)" OFF)
set(rocketnet_float_harnesses ${ROCKETNET_TOP_LEVEL})
if(ROCKETNET_FIXED_POINT)
    set(rocketnet_float_harnesses OFF)
endif()
option(ROCKETNET_BUILD_TESTS "Build the native tests and ABI fixtures" ${ROCKETNET_TOP_LEVEL})
option(ROCKETNET_BUILD_EXAMPLES "Build the client/server examples" ${rocketnet_float_harnesses})
option(ROCKETNET_BUILD_TOOLS "Build keygen and soak tools" ${rocketnet_float_harnesses})
option(ROCKETNET_XDP "Build the Linux XDP transport and embed its BPF program" ON)
option(ROCKETNET_IO_URING "Build the io_uring server transport against liburing when it is found (Linux)" ON)
option(ROCKETNET_SANITIZE_ADDRESS "Build every target with AddressSanitizer" OFF)
# ROCKETNET_DEV (sdk/rocketnet.h) is the one switch for everything that exists
# for tests: ON, the default, builds rocketnet and rocketnet_shared as development libraries
# (ROCKETNET_DEV=1). A production build is -DROCKETNET_DEV=OFF: the installed
# libraries then carry no simulator, test seam, development key or token
# minting, and refuse the development keys, tokens and test packet filter.
# rocketnet_dev and rocketnet_shared_dev are ROCKETNET_DEV=1 in every build.
option(ROCKETNET_DEV "Build rocketnet, rocketnet_shared and the unit test library with ROCKETNET_DEV=1 (OFF for production)" ON)
if(ROCKETNET_BUILD_TESTS AND NOT ROCKETNET_BUILD_SHARED)
    message(FATAL_ERROR
        "ROCKETNET_BUILD_TESTS=ON requires ROCKETNET_BUILD_SHARED=ON "
        "(functional tests load rocketnet_shared and rocketnet_shared_dev); "
        "pass -DROCKETNET_BUILD_TESTS=OFF to omit shared libraries")
endif()
if(ROCKETNET_BUILD_TESTS AND NOT ROCKETNET_BUILD_DEV_LIBRARIES)
    message(FATAL_ERROR
        "ROCKETNET_BUILD_TESTS=ON requires ROCKETNET_BUILD_DEV_LIBRARIES=ON "
        "(test targets link rocketnet_dev and load rocketnet_shared_dev); "
        "pass -DROCKETNET_BUILD_TESTS=OFF to omit build-tree development libraries")
endif()
if(ROCKETNET_BUILD_EXAMPLES AND NOT ROCKETNET_BUILD_DEV_LIBRARIES)
    message(FATAL_ERROR
        "ROCKETNET_BUILD_EXAMPLES=ON requires ROCKETNET_BUILD_DEV_LIBRARIES=ON "
        "(examples link rocketnet_dev); "
        "pass -DROCKETNET_BUILD_EXAMPLES=OFF to omit build-tree development libraries")
endif()
if(ROCKETNET_BUILD_TOOLS AND NOT ROCKETNET_BUILD_DEV_LIBRARIES)
    message(FATAL_ERROR
        "ROCKETNET_BUILD_TOOLS=ON requires ROCKETNET_BUILD_DEV_LIBRARIES=ON "
        "(tools link rocketnet_dev); "
        "pass -DROCKETNET_BUILD_TOOLS=OFF to omit build-tree development libraries")
endif()
if(ROCKETNET_SANITIZE_ADDRESS)
    if(MSVC)
        add_compile_options(/fsanitize=address /Zi)
        add_link_options(/DEBUG /INCREMENTAL:NO)
        if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
            # clang-cl links through lld-link, which, unlike cl's link step,
            # adds no AddressSanitizer runtime: name the dynamic runtime and
            # its thunk from clang's own resource directory
            execute_process(COMMAND "${CMAKE_C_COMPILER}" -print-resource-dir
                OUTPUT_VARIABLE ROCKETNET_CLANG_RESOURCE_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
            set(ROCKETNET_ASAN_RUNTIME_DIR "${ROCKETNET_CLANG_RESOURCE_DIR}/lib/windows")
            add_link_options("${ROCKETNET_ASAN_RUNTIME_DIR}/clang_rt.asan_dynamic-x86_64.lib"
                             "${ROCKETNET_ASAN_RUNTIME_DIR}/clang_rt.asan_dynamic_runtime_thunk-x86_64.lib")
        else()
            get_filename_component(ROCKETNET_ASAN_RUNTIME_DIR "${CMAKE_C_COMPILER}" DIRECTORY)
        endif()
    else()
        add_compile_options(-fsanitize=address)
        add_link_options(-fsanitize=address)
    endif()
endif()
set(ROCKETNET_TRANSPORT_REGISTRY_HEADER "" CACHE FILEPATH "Additional native transport registry rows (.inc)")
set(ROCKETNET_TRANSPORT_SOURCES "" CACHE STRING "Additional native transport source files")
if(ROCKETNET_TRANSPORT_REGISTRY_HEADER)
    get_filename_component(ROCKETNET_TRANSPORT_REGISTRY_HEADER "${ROCKETNET_TRANSPORT_REGISTRY_HEADER}" ABSOLUTE)
    if(NOT EXISTS "${ROCKETNET_TRANSPORT_REGISTRY_HEADER}")
        message(FATAL_ERROR "Transport registry header does not exist: ${ROCKETNET_TRANSPORT_REGISTRY_HEADER}")
    endif()
endif()
set(CMAKE_TARGET_MESSAGES OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(ROCKETNET_TOP_LEVEL)
    if(NOT DEFINED CMAKE_LIBRARY_OUTPUT_DIRECTORY)
        set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/bin")
    endif()
    if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
        set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/bin")
    endif()
endif()
if(ROCKETNET_SANITIZE_ADDRESS AND MSVC AND DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    # executables land in bin/<config>/ under a multi-config generator and in
    # bin/ under a single-config one (Ninja); the runtime goes beside them
    get_property(ROCKETNET_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(ROCKETNET_MULTI_CONFIG)
        set(ROCKETNET_ASAN_RUNTIME_DEST "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>")
    else()
        set(ROCKETNET_ASAN_RUNTIME_DEST "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    endif()
    if(EXISTS "${ROCKETNET_ASAN_RUNTIME_DIR}/clang_rt.asan_dynamic-x86_64.dll")
        add_custom_target(rocketnet_asan_runtime ALL
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${ROCKETNET_ASAN_RUNTIME_DEST}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${ROCKETNET_ASAN_RUNTIME_DIR}/clang_rt.asan_dynamic-x86_64.dll"
                "${ROCKETNET_ASAN_RUNTIME_DEST}/clang_rt.asan_dynamic-x86_64.dll"
            VERBATIM)
    endif()
endif()

set(ROCKETNET_HISTORY_PACKETS 4096 CACHE STRING "Per-connection sequence history memory budget (4096..32768, multiple of 64)")
if(NOT ROCKETNET_HISTORY_PACKETS MATCHES "^[0-9]+$")
    message(FATAL_ERROR "ROCKETNET_HISTORY_PACKETS must be an integer")
endif()
math(EXPR ROCKETNET_HISTORY_REMAINDER "${ROCKETNET_HISTORY_PACKETS} % 64")
if(ROCKETNET_HISTORY_PACKETS LESS 4096 OR ROCKETNET_HISTORY_PACKETS GREATER 32768 OR NOT ROCKETNET_HISTORY_REMAINDER EQUAL 0)
    message(FATAL_ERROR "ROCKETNET_HISTORY_PACKETS must be a multiple of 64 between 4096 and 32768")
endif()

# The most clients one server holds (sdk/rocketnet.h ROCKETNET_MAX_CLIENTS).
# 1000 is the supported default; -DROCKETNET_MAX_CLIENTS=10000 builds a larger
# server, and every limit that serves all clients derives from it (docs/BUILDING.md,
# "Maximum clients").
set(ROCKETNET_MAX_CLIENTS 1000 CACHE STRING "Maximum clients per server (512..262144, low bandwidth required above 32768)")
if(NOT ROCKETNET_MAX_CLIENTS MATCHES "^[0-9]+$")
    message(FATAL_ERROR "ROCKETNET_MAX_CLIENTS must be an integer")
endif()
if(ROCKETNET_MAX_CLIENTS LESS 512 OR ROCKETNET_MAX_CLIENTS GREATER 262144)
    message(FATAL_ERROR "ROCKETNET_MAX_CLIENTS must be 512..262144")
endif()

set(ROCKETNET_XDP_MEMORY_MIB 8192 CACHE STRING "Maximum XDP queues plus UMEM allocation in MiB")
set(ROCKETNET_MEMORY_BUDGET_DEFINITIONS ROCKETNET_XDP_MEMORY_MIB=${ROCKETNET_XDP_MEMORY_MIB})
foreach(budget ROCKETNET_XDP_MEMORY_MIB)
    if(NOT ${budget} MATCHES "^[0-9]+$")
        message(FATAL_ERROR "${budget} must be an integer")
    endif()
    if(${budget} LESS 1 OR ${budget} GREATER 1048576)
        message(FATAL_ERROR "${budget} must be 1..1048576 MiB")
    endif()
endforeach()

# The tree's own build settings. Directory scope reaches every target this
# directory and its subdirectories create (the libraries, tests, examples and
# tools) and enters no target's INTERFACE, so neither the installed package
# nor a parent project that adds this directory receives them: the strict
# floating-point floor (docs/BUILDING.md, "Floating point") and the memory budgets
# the internal headers read (sdk/rocketnet_history.h:13, sdk/rocketnet_memory.h:7-11).
# clang-cl (Clang with the MSVC command line) maps /fp:precise to
# -ffp-contract=on, which fuses a*b+c within an expression wherever the target
# has FMA (the aarch64 baseline, or x64 with /arch:AVX2), so it also takes
# -ffp-contract=off through -Xclang. /clang:-ffp-contract=off is not used: the
# driver warns that it overrides the precise model /fp:precise selects (and the
# Visual Studio toolset passes /fp:precise by default), and /WX fails on that
# warning. rocketnet_check_fp_floor at the end of this file fails the configure
# when any target lacks its family's floor.
if(MSVC AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
    set(ROCKETNET_FP_FLOOR /fp:precise "SHELL:-Xclang -ffp-contract=off")
elseif(MSVC)
    set(ROCKETNET_FP_FLOOR /fp:precise)
else()
    set(ROCKETNET_FP_FLOOR -ffp-contract=off)
endif()
add_compile_options(${ROCKETNET_FP_FLOOR})
# The warning floor, at the same directory scope so every target this tree
# builds carries it, the vendored sodium source included (sodium/NOTES.md):
# a customer compiles these sources inside their game with their own warning
# flags, so the tree ships with no warning at the floor and the floor fails
# the build. ROCKETNET_STRICT_WARNINGS, on by default, adds the strict set a
# game is likely to use (conversion, sign, shadow, cast-qual, format=2, undef,
# double-promotion), so it fails the build too; clang-cl takes the same set
# beside /W4. ROCKETNET_WARNINGS_AS_ERRORS=OFF keeps the warnings and drops
# only the failure, for a compiler newer than the ones the tree is checked on.
option(ROCKETNET_WARNINGS_AS_ERRORS "Fail the build on any compiler warning" ON)
option(ROCKETNET_STRICT_WARNINGS "Add the strict warning set (conversion, shadow, sign, format, undef)" ON)
if(MSVC)
    add_compile_options(/W4)
    if(ROCKETNET_STRICT_WARNINGS AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
        add_compile_options(-Wshadow -Wconversion -Wsign-conversion -Wcast-qual -Wformat=2 -Wundef -Wdouble-promotion)
    endif()
    if(ROCKETNET_WARNINGS_AS_ERRORS)
        add_compile_options(/WX)
    endif()
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
    if(ROCKETNET_STRICT_WARNINGS)
        add_compile_options(-Wshadow -Wconversion -Wsign-conversion -Wcast-qual -Wformat=2 -Wundef -Wdouble-promotion)
    endif()
    if(ROCKETNET_WARNINGS_AS_ERRORS)
        add_compile_options(-Werror)
    endif()
endif()
add_compile_definitions(
    ROCKETNET_MAX_CLIENTS=${ROCKETNET_MAX_CLIENTS}
    ROCKETNET_HISTORY_PACKETS=${ROCKETNET_HISTORY_PACKETS}
    ${ROCKETNET_MEMORY_BUDGET_DEFINITIONS})

# cl (MSVC, not clang-cl: the condition the floating-point floor above uses)
# has no pthreads, so FindThreads' three pthread probes always fail there and
# it settles on Windows threads with no flag or library. Their results are
# given here so the configure does not compile and link them; the outcome
# (Threads::Threads, empty) is the one the probes reach. They are plain
# variables, not cache entries: the check macros skip a probe whose result
# variable is defined, and a parent project's own cached results stay its own.
if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
    set(CMAKE_HAVE_LIBC_PTHREAD "")
    set(CMAKE_HAVE_PTHREADS_CREATE "")
    set(CMAKE_HAVE_PTHREAD_CREATE "")
endif()
include(cmake/RocketNetDependencies.cmake)

if(NOT ROCKETNET_USE_SYSTEM_SODIUM)
    set(ROCKETNET_SODIUM_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/sodium/sodium.c")
    # the vendor has no configure step, so sodium_memzero (sodium/sodium.c:176)
    # falls to its volatile byte loop unless a HAVE_ macro names the platform
    # wipe; glibc and musl have explicit_bzero and Darwin has memset_s (C11
    # Annex K, which sodium.c asks for with __STDC_WANT_LIB_EXT1__), the wipes
    # libsodium's own configure picks there. Only key material is wiped (a few
    # hundred bytes per object), so the loop's speed no longer matters, but the
    # platform wipe is the one libsodium itself uses.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set_property(SOURCE "${ROCKETNET_SODIUM_SOURCE}" APPEND PROPERTY COMPILE_DEFINITIONS HAVE_EXPLICIT_BZERO=1)
    elseif(APPLE)
        set_property(SOURCE "${ROCKETNET_SODIUM_SOURCE}" APPEND PROPERTY COMPILE_DEFINITIONS HAVE_MEMSET_S=1)
    endif()
endif()
function(rocketnet_use_sodium target)
    if(ROCKETNET_USE_SYSTEM_SODIUM)
        target_link_libraries(${target} PRIVATE RocketNet::Sodium)
        # every source of the target then takes the system <sodium.h> and its
        # unprefixed names (the vendored header prefixes them for the bundled
        # build): the test, tool and fuzz sources test this macro
        target_compile_definitions(${target} PRIVATE ROCKETNET_USE_SYSTEM_SODIUM=1)
    else()
        # Only this build owns the privately prefixed RNG state in sodium.c.
        # The lifecycle source must never close an application's system sodium.
        target_compile_definitions(${target} PRIVATE ROCKETNET_BUNDLED_SODIUM=1)
        target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/sodium")
    endif()
endfunction()

# server_xdp.o is compiled here, at build time, and embedded in the library as
# bytes (cmake/EmbedXdp.cmake); the server host needs no compiler. Only the
# Linux xdp server transport includes the generated header. The object's ELF
# byte order is then checked against the library's
# (cmake/CheckXdpObjectByteOrder.cmake), so a cross build cannot embed an
# object for the build machine's byte order.
include(cmake/XdpSources.cmake)
set(ROCKETNET_XDP_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/rocketnet_server_xdp.h")
set(ROCKETNET_XDP_OBJECT "${CMAKE_CURRENT_BINARY_DIR}/generated/server_xdp.o")
#
# The build is tolerant: ROCKETNET_XDP=ON builds XDP only where a clang with
# the BPF target and an AF_XDP provider are found (libbpf plus libxdp, or
# legacy libbpf with bpf/xsk.h; cmake/RocketNetDependencies.cmake). Without them
# ROCKETNET_XDP turns OFF for this build, exactly as if configured OFF: no
# embedded program, no XDP code in the library, no libbpf or libxdp link, and
# a transport list naming xdp refuses it with TRANSPORT_NOT_BUILT.
set(ROCKETNET_BPF_CLANG "")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(ROCKETNET_XDP)
        find_program(ROCKETNET_CLANG clang)
    endif()
    if(ROCKETNET_XDP AND ROCKETNET_CLANG)
        execute_process(COMMAND "${ROCKETNET_CLANG}" -print-targets
            OUTPUT_VARIABLE ROCKETNET_CLANG_TARGETS ERROR_QUIET)
        if(ROCKETNET_CLANG_TARGETS MATCHES "[ \t\n]bpf[ \t]")
            set(ROCKETNET_BPF_CLANG "${ROCKETNET_CLANG}")
        endif()
    endif()
    if(NOT ROCKETNET_XDP)
        message(STATUS "XDP off: ROCKETNET_XDP=OFF; the xdp transport is unavailable; BPF/libxdp are not required")
    elseif(NOT ROCKETNET_BPF_CLANG)
        message(STATUS "XDP off: no clang with the BPF target was found, so XDP is compiled out of this build")
        set(ROCKETNET_XDP OFF)
    elseif(NOT TARGET RocketNet::Bpf OR NOT TARGET RocketNet::Xdp)
        message(STATUS "XDP off: libbpf or AF_XDP headers/library were not found, so XDP is compiled out of this build")
        set(ROCKETNET_XDP OFF)
    elseif(NOT CMAKE_C_BYTE_ORDER MATCHES "^(LITTLE|BIG)_ENDIAN$")
        message(STATUS "XDP off: the target's byte order is not known, so the BPF program cannot be compiled for it and XDP is compiled out of this build")
        set(ROCKETNET_XDP OFF)
    endif()
endif()
# The BPF program is compiled for the target's byte order (bpfel or bpfeb),
# never the build host's: the kernel that loads it runs on the target.
set(ROCKETNET_BPF_TARGET "")
if(CMAKE_C_BYTE_ORDER STREQUAL "LITTLE_ENDIAN")
    set(ROCKETNET_BPF_TARGET bpfel)
elseif(CMAKE_C_BYTE_ORDER STREQUAL "BIG_ENDIAN")
    set(ROCKETNET_BPF_TARGET bpfeb)
endif()
# One value for every target in the tree: the library, the unit suite, the
# functional suite and the tools agree on whether the XDP transport exists.
add_compile_definitions($<$<PLATFORM_ID:Linux>:ROCKETNET_XDP=$<BOOL:${ROCKETNET_XDP}>>)
add_compile_definitions($<$<PLATFORM_ID:Linux>:ROCKETNET_XDP_LEGACY_LIBBPF=$<BOOL:${ROCKETNET_XDP_LEGACY_LIBBPF}>>)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ROCKETNET_XDP)
    find_program(ROCKETNET_XXD xxd REQUIRED)
    execute_process(COMMAND "${CMAKE_C_COMPILER}" -dumpmachine
        OUTPUT_VARIABLE ROCKETNET_MULTIARCH OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/xdp-build-settings.txt"
        CONTENT "${ROCKETNET_BPF_CLANG}\n${ROCKETNET_BPF_TARGET}\n${ROCKETNET_MULTIARCH}\n${ROCKETNET_HISTORY_PACKETS}\n${ROCKETNET_MAX_CLIENTS}\n")
    add_custom_command(OUTPUT "${ROCKETNET_XDP_HEADER}"
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/generated"
            "-DXXD=${ROCKETNET_XXD}"
            "-DCLANG=${ROCKETNET_BPF_CLANG}"
            "-DBPF_TARGET=${ROCKETNET_BPF_TARGET}"
            "-DMULTIARCH=${ROCKETNET_MULTIARCH}"
            "-DHISTORY_PACKETS=${ROCKETNET_HISTORY_PACKETS}"
            "-DMAX_CLIENTS=${ROCKETNET_MAX_CLIENTS}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedXdp.cmake"
        COMMAND "${CMAKE_COMMAND}"
            "-DOBJECT=${ROCKETNET_XDP_OBJECT}"
            "-DHEADER=${ROCKETNET_XDP_HEADER}"
            "-DBYTE_ORDER=${CMAKE_C_BYTE_ORDER}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckXdpObjectByteOrder.cmake"
        BYPRODUCTS "${ROCKETNET_XDP_OBJECT}"
        DEPENDS ${ROCKETNET_XDP_SOURCES} cmake/XdpSources.cmake cmake/EmbedXdp.cmake cmake/CheckXdpObjectByteOrder.cmake
            "${CMAKE_CURRENT_BINARY_DIR}/generated/xdp-build-settings.txt"
        VERBATIM)
    add_custom_target(rocketnet_xdp_header DEPENDS "${ROCKETNET_XDP_HEADER}")
else()
    add_custom_target(rocketnet_xdp_header)
endif()

# The SDK's library sources are one list, shared with every application that
# vendors sdk/ (cmake/RocketnetSources.cmake; tools/check_sdk_sources.py).
include(cmake/RocketnetSources.cmake)
set(ROCKETNET_SOURCE
    ${ROCKETNET_SDK_SOURCES}
    ${ROCKETNET_TRANSPORT_SOURCES}
)

# Hardening applies to every optimized configuration: _FORTIFY_SOURCE needs
# optimization, and Debug and an empty build type have none.
set(ROCKETNET_HARDEN_CONFIGS "$<CONFIG:Release,RelWithDebInfo,MinSizeRel>")

if(ROCKETNET_HARDEN)
    # cl (MSVC, not clang-cl) refuses both GCC flags, so these probes always
    # failed there and the targets took neither; under cl they are not run.
    foreach(language C CXX)
        if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
            break()
        elseif(language STREQUAL "C")
            check_c_compiler_flag("-fstack-protector-strong" ROCKETNET_C_STACK_PROTECTOR)
            check_c_compiler_flag("-fcf-protection" ROCKETNET_C_CF_PROTECTION)
        else()
            check_cxx_compiler_flag("-fstack-protector-strong" ROCKETNET_CXX_STACK_PROTECTOR)
            check_cxx_compiler_flag("-fcf-protection" ROCKETNET_CXX_CF_PROTECTION)
        endif()
    endforeach()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        check_linker_flag(CXX "-Wl,-z,relro,-z,now" ROCKETNET_LINK_RELRO_NOW)
    endif()
endif()

# The warning floor is directory-wide (the add_compile_options above the
# dependencies), so it reaches every target, named here or not. The function
# stays as the place a target names the floor it is checked against; it adds
# nothing the directory scope has not already given the target.
function(rocketnet_warning_floor target)
endfunction()

# The suites' stack. A case keeps internal objects on its stack: the client
# protocol is 1.4 MB at ROCKETNET_HISTORY_PACKETS=32768, and some 150 test
# frames hold one or more. MSVC links an executable with a 1 MB stack, where
# Linux and macOS start the main thread on 8 MB, so the suites link with the
# same 8 MB on Windows. The library's own frames stay small (none over 64 KB
# at that history), so nothing outside the suites is given more.
function(rocketnet_suite_stack target)
    if(MSVC)
        target_link_options(${target} PRIVATE /STACK:8388608)
    endif()
endfunction()

# The public include directory: rocketnet.h alone, copied from sdk/ at
# configure time (an edit to sdk/rocketnet.h reconfigures). A parent project's
# add_subdirectory(rocketnet) and RocketNet::rocketnet hand it this directory
# and nothing else, so a consumer that includes an internal header fails to
# compile (tools/package_consumer, the embedded internal_header_refused test).
set(ROCKETNET_PUBLIC_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/rocketnet_public_include")
configure_file(sdk/rocketnet.h "${ROCKETNET_PUBLIC_INCLUDE_DIR}/rocketnet.h" COPYONLY)

# Explicit STATIC: a parent's BUILD_SHARED_LIBS must not change the target's meaning.
add_library(rocketnet STATIC ${ROCKETNET_SOURCE} ${ROCKETNET_SODIUM_SOURCE})
if(ROCKETNET_BUILD_SHARED)
    add_library(rocketnet_shared SHARED ${ROCKETNET_SOURCE} ${ROCKETNET_SODIUM_SOURCE})
endif()
# The standalone documentation checker invokes the C compiler directly. Give
# its rocketnet consumer the same public header mode as this library.
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/docs-rocketnet-dev-mode" CONTENT "$<BOOL:${ROCKETNET_DEV}>\n")

# The development library: the same source compiled with ROCKETNET_DEV=1,
# so the dev flow (examples, functional suite, soak) keeps the
# development token minting and accepts the published development keys that the
# production library refuses. Never installed: it is a build-tree dev aid.
if(ROCKETNET_BUILD_DEV_LIBRARIES)
    add_library(rocketnet_dev STATIC ${ROCKETNET_SOURCE} ${ROCKETNET_SODIUM_SOURCE})
endif()
# The development shared library: the same source with ROCKETNET_DEV=1,
# for native development-mode loopback and ABI checks. Never
# installed; the production shared library must not carry the minting symbol.
if(ROCKETNET_BUILD_SHARED AND ROCKETNET_BUILD_DEV_LIBRARIES)
    add_library(rocketnet_shared_dev SHARED ${ROCKETNET_SOURCE} ${ROCKETNET_SODIUM_SOURCE})
endif()
add_library(RocketNet::rocketnet ALIAS rocketnet)
if(TARGET rocketnet_shared)
    add_library(RocketNet::rocketnet_shared ALIAS rocketnet_shared)
endif()

# The soname follows SDK layout/calling compatibility, independently of wire version.
# ABI revision 2 (librocketnet.so.2): 1.4.0 removed 1.3 functions and changed the
# rocketnet_create_dev_connect_token signature, so a 1.3 binary refuses to load.
set(ROCKETNET_ABI_SOVERSION 2)
if(TARGET rocketnet_shared)
    set_target_properties(rocketnet_shared PROPERTIES
        OUTPUT_NAME rocketnet ARCHIVE_OUTPUT_NAME rocketnet_import
        VERSION ${PROJECT_VERSION} SOVERSION ${ROCKETNET_ABI_SOVERSION}
        C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
endif()
if(TARGET rocketnet_shared_dev)
    set_target_properties(rocketnet_shared_dev PROPERTIES
        OUTPUT_NAME rocketnet_dev ARCHIVE_OUTPUT_NAME rocketnet_dev_import
        VERSION ${PROJECT_VERSION} SOVERSION ${ROCKETNET_ABI_SOVERSION}
        C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
endif()

# The effective archive/import library name a target writes: ARCHIVE_OUTPUT_NAME,
# else OUTPUT_NAME, else the target name.
function(rocketnet_effective_archive_name target outvar)
    get_target_property(archive_name ${target} ARCHIVE_OUTPUT_NAME)
    get_target_property(output_name ${target} OUTPUT_NAME)
    if(archive_name AND NOT archive_name STREQUAL "archive_name-NOTFOUND")
        set(${outvar} "${archive_name}" PARENT_SCOPE)
    elseif(output_name AND NOT output_name STREQUAL "output_name-NOTFOUND")
        set(${outvar} "${output_name}" PARENT_SCOPE)
    else()
        set(${outvar} "${target}" PARENT_SCOPE)
    endif()
endfunction()

# A static library and a shared library's import library must not share an
# archive/import name, or whichever writes last wins on Windows and every
# target that links the static library pulls the DLL's import stubs instead.
set(rocketnet_static_targets rocketnet)
if(TARGET rocketnet_dev)
    list(APPEND rocketnet_static_targets rocketnet_dev)
endif()
set(rocketnet_shared_targets)
if(TARGET rocketnet_shared)
    list(APPEND rocketnet_shared_targets rocketnet_shared)
endif()
if(TARGET rocketnet_shared_dev)
    list(APPEND rocketnet_shared_targets rocketnet_shared_dev)
endif()
foreach(static_target IN LISTS rocketnet_static_targets)
    foreach(shared_target IN LISTS rocketnet_shared_targets)
        rocketnet_effective_archive_name(${static_target} static_archive_name)
        rocketnet_effective_archive_name(${shared_target} shared_archive_name)
        if(static_archive_name STREQUAL shared_archive_name)
            message(FATAL_ERROR
                "static library ${static_target} archive \"${static_archive_name}\" and "
                "shared library ${shared_target} import archive \"${shared_archive_name}\" collide")
        endif()
    endforeach()
endforeach()

if(TARGET rocketnet_shared)
    target_compile_definitions(rocketnet_shared PUBLIC ROCKETNET_SHARED PRIVATE ROCKETNET_BUILDING_DLL)
endif()
if(TARGET rocketnet_shared_dev)
    target_compile_definitions(rocketnet_shared_dev PUBLIC ROCKETNET_SHARED PRIVATE ROCKETNET_BUILDING_DLL)
endif()
# The packet cipher on arm64 (sdk/rocketnet_aead.h): one assembly file and the
# headers it includes, read from the tree the caller names. Nothing of AWS-LC is
# in this repository, and nothing is downloaded.
set(ROCKETNET_AWS_LC_SOURCE "")
if(ROCKETNET_AWS_LC_DIR)
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$" OR WIN32)
        message(FATAL_ERROR "ROCKETNET_AWS_LC_DIR is for arm64 Linux, Android and Apple builds; this one is ${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(APPLE)
        set(rocketnet_aws_lc_platform ios-aarch64)
    else()
        set(rocketnet_aws_lc_platform linux-aarch64)
    endif()
    set(ROCKETNET_AWS_LC_SOURCE "${ROCKETNET_AWS_LC_DIR}/generated-src/${rocketnet_aws_lc_platform}/crypto/cipher_extra/chacha20_poly1305_armv8.S")
    if(NOT EXISTS "${ROCKETNET_AWS_LC_SOURCE}")
        message(FATAL_ERROR "ROCKETNET_AWS_LC_DIR: no ${ROCKETNET_AWS_LC_SOURCE}")
    endif()
    enable_language(ASM)
    set_source_files_properties("${ROCKETNET_AWS_LC_SOURCE}" PROPERTIES COMPILE_OPTIONS "-I${ROCKETNET_AWS_LC_DIR}/include")
endif()

foreach(target IN LISTS rocketnet_static_targets rocketnet_shared_targets)
    if(ROCKETNET_AWS_LC_SOURCE)
        target_sources(${target} PRIVATE "${ROCKETNET_AWS_LC_SOURCE}")
        target_compile_definitions(${target} PRIVATE ROCKETNET_AWS_LC_AEAD=1)
    endif()
    if(ROCKETNET_FIXED_POINT)
        target_compile_definitions(${target} PUBLIC ROCKETNET_FIXED_POINT=1)
        set_target_properties(${target} PROPERTIES OUTPUT_NAME "${target}_fixed" ARCHIVE_OUTPUT_NAME "${target}_fixed")
    endif()
    add_dependencies(${target} rocketnet_xdp_header)
    set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_features(${target} PRIVATE cxx_std_11)
    rocketnet_warning_floor(${target})
    # PUBLIC: a consumer's rocketnet.h must see the value its library was
    # built with, and the header's default is 1.
    if(ROCKETNET_DEV OR target STREQUAL "rocketnet_dev" OR target STREQUAL "rocketnet_shared_dev")
        target_compile_definitions(${target} PUBLIC ROCKETNET_DEV=1)
    else()
        target_compile_definitions(${target} PUBLIC ROCKETNET_DEV=0)
    endif()
    # PUBLIC for the same reason: the consumer's ROCKETNET_MAX_CLIENTS is the
    # library's.
    target_compile_definitions(${target} PUBLIC ROCKETNET_MAX_CLIENTS=${ROCKETNET_MAX_CLIENTS})
    if(ROCKETNET_TRANSPORT_REGISTRY_HEADER)
        target_compile_definitions(${target} PRIVATE "ROCKETNET_TRANSPORT_REGISTRY_HEADER=\"${ROCKETNET_TRANSPORT_REGISTRY_HEADER}\"")
    endif()
    target_compile_definitions(${target} PRIVATE
        ROCKETNET_HISTORY_PACKETS=${ROCKETNET_HISTORY_PACKETS}
        ${ROCKETNET_MEMORY_BUDGET_DEFINITIONS})
    target_include_directories(${target} BEFORE PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
    # A consumer sees only rocketnet.h: the public include directory holds
    # that one header (ROCKETNET_PUBLIC_INCLUDE_DIR below), the install
    # interface is the installed include directory holding the same one file,
    # and sdk/ with the internal headers stays private to the library.
    target_include_directories(${target}
        PUBLIC
            "$<BUILD_INTERFACE:${ROCKETNET_PUBLIC_INCLUDE_DIR}>"
            "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
    rocketnet_use_sodium(${target})
    target_link_libraries(${target} PRIVATE Threads::Threads)
    # Family strict floating-point floor for the library's own compile; a
    # consumer's floating-point flags stay its own.
    if(MSVC)
        # Static compiler symbols must not race the shared library linker PDB
        # when both targets use the rocketnet output name in an embedded build.
        set_target_properties(${target} PROPERTIES COMPILE_PDB_NAME "${target}_compile")
    endif()
    target_compile_options(${target} PRIVATE ${ROCKETNET_FP_FLOOR})
    if(ROCKETNET_HARDEN)
        target_compile_definitions(${target} PRIVATE "$<${ROCKETNET_HARDEN_CONFIGS}:_FORTIFY_SOURCE=2>")
        foreach(language C CXX)
            if(ROCKETNET_${language}_STACK_PROTECTOR)
                target_compile_options(${target} PRIVATE
                    "$<$<AND:${ROCKETNET_HARDEN_CONFIGS},$<COMPILE_LANGUAGE:${language}>>:-fstack-protector-strong>")
            endif()
            if(ROCKETNET_${language}_CF_PROTECTION)
                target_compile_options(${target} PRIVATE
                    "$<$<AND:${ROCKETNET_HARDEN_CONFIGS},$<COMPILE_LANGUAGE:${language}>>:-fcf-protection>")
            endif()
        endforeach()
    endif()
    if(APPLE)
        target_link_libraries(${target} PRIVATE "-framework CoreFoundation")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(${target} PRIVATE ROCKETNET_XDP=$<BOOL:${ROCKETNET_XDP}>)
        if(ROCKETNET_XDP)
            target_link_libraries(${target} PRIVATE RocketNet::Bpf RocketNet::Xdp)
        endif()
        if(TARGET RocketNet::Uring)
            target_link_libraries(${target} PRIVATE RocketNet::Uring)
            target_compile_definitions(${target} PRIVATE ROCKETNET_IO_URING=1)
        endif()
    endif()
endforeach()
# This project's own tests, tools and examples are white-box: every target
# created after this point in this directory sees sdk/ and its internal
# headers. Directory scope never reaches a parent project's targets.
include_directories("${CMAKE_CURRENT_SOURCE_DIR}/sdk")

if(ROCKETNET_HARDEN AND ROCKETNET_LINK_RELRO_NOW AND TARGET rocketnet_shared)
    target_link_options(rocketnet_shared PRIVATE "$<${ROCKETNET_HARDEN_CONFIGS}:-Wl,-z,relro,-z,now>")
endif()

# The public header at the strictest level each compiler has, in the default
# build: a translation unit holding only rocketnet.h, as C and as C++
# (tools/header_warnings). Every game that includes the header compiles it
# with its own flags, so the header must be clean under all of them. Angle
# bracket includes are the compiler's own headers, never ours, so MSVC reads
# them at /external:W0.
add_library(rocketnet_header_warnings OBJECT
    tools/header_warnings/header_warnings.c
    tools/header_warnings/header_warnings.cpp)
target_include_directories(rocketnet_header_warnings PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
    # C4820 (padding added) is MSVC's -Wpadded: layout, not a defect.
    # Before VS 2019 16.10 (MSVC 19.29) the /external switches need
    # /experimental:external, or cl ignores them with D9007.
    if(MSVC_VERSION LESS 1929)
        target_compile_options(rocketnet_header_warnings PRIVATE /experimental:external)
    endif()
    target_compile_options(rocketnet_header_warnings PRIVATE /Wall /wd4820 /external:anglebrackets /external:W0)
elseif(CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_options(rocketnet_header_warnings PRIVATE -Weverything -Wno-padded)
    check_c_compiler_flag("-Wno-poison-system-directories" ROCKETNET_C_NO_POISON_SYSTEM_DIRECTORIES)
    if(ROCKETNET_C_NO_POISON_SYSTEM_DIRECTORIES)
        target_compile_options(rocketnet_header_warnings PRIVATE -Wno-poison-system-directories)
    endif()
else()
    target_compile_options(rocketnet_header_warnings PRIVATE
        -Wshadow -Wconversion -Wsign-conversion -Wcast-qual -Wformat=2 -Wundef -Wdouble-promotion)
endif()

if(ROCKETNET_BUILD_BROWSER_ECHO)
    add_executable(rn_echo proxy/test/echo.cpp)
    target_link_libraries(rn_echo PRIVATE rocketnet_dev)
endif()
if(ROCKETNET_BUILD_GATEWAY)
    add_subdirectory(gateway)
endif()
if(ROCKETNET_BUILD_EXAMPLES)
    add_executable(client tests/client_server/client.c)
    target_link_libraries(client PRIVATE rocketnet_dev)
    add_executable(server tests/client_server/server.c tests/echo_payload.cpp)
    target_link_libraries(server PRIVATE rocketnet_dev)
    add_executable(happy_server tools/happy_path/happy_server.c)
    target_link_libraries(happy_server PRIVATE rocketnet_dev)
    add_executable(happy_client tools/happy_path/happy_client.c)
    target_link_libraries(happy_client PRIVATE rocketnet_dev)
    # the cross-endian interoperability check (tools/bigendian/interop.c):
    # one end of a real connection, run against the other byte order by
    # .github/workflows/nightly-bigendian-system.yml
    add_executable(bigendian_interop tools/bigendian/interop.c)
    target_link_libraries(bigendian_interop PRIVATE rocketnet_dev)
    add_executable(outage_pair tools/outage_pair/outage_pair.c)
    target_link_libraries(outage_pair PRIVATE rocketnet_dev)
    # the cross-version check's harness (tools/xver/xver.c): one end of a real
    # connection, run against an end built from another release by
    # .github/workflows/nightly-xver.yml. Built here so a public API change
    # that breaks it fails per commit. POSIX only (getpid, unistd.h).
    if(NOT WIN32)
        add_executable(xver tools/xver/xver.c)
        target_link_libraries(xver PRIVATE rocketnet_dev)
    endif()
    add_subdirectory(examples)
endif()
if(ROCKETNET_BUILD_TESTS AND ROCKETNET_FIXED_POINT)
    add_executable(test_fixed tests/test_fixed.cpp sdk/rocketnet_tests.cpp tests/c_caller.c)
    target_link_libraries(test_fixed PRIVATE rocketnet_dev)
    target_include_directories(test_fixed PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
    rocketnet_use_sodium(test_fixed)
    rocketnet_warning_floor(test_fixed)
elseif(ROCKETNET_BUILD_TESTS)
    # tests/oss-fuzz/build.sh is the one build path that does not go through this
    # file, so the -ffp-contract=off floor has to be pinned there separately:
    # this holds every $CC/$CXX compile line in it to the flag. A build target,
    # not a ctest: the unit binary's target name "test" is reserved once CTest
    # is enabled. ci.yml runs the same script beside tools/check_fp_contract.sh.
    add_custom_target(oss_fuzz_fp_contract
        COMMAND ${CMAKE_COMMAND}
            -DROCKETNET_OSS_FUZZ_BUILD_SCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/tests/oss-fuzz/build.sh
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_oss_fuzz_fp_contract.cmake
        VERBATIM)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_custom_target(check_header_guards
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_header_guards.py" --self-test
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_header_guards.py"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            VERBATIM)
    endif()
    # A real C translation unit must link the internal token helpers used by
    # tests/client_server/client.c and tests/soak/soak.c against their C++ implementation.
    add_executable(test_internal_c tools/internal_c/main.c)
    set_target_properties(test_internal_c PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    target_link_libraries(test_internal_c PRIVATE rocketnet_dev)
    rocketnet_warning_floor(test_internal_c)
    add_executable(test_sodium tests/test_sodium.c)
    target_link_libraries(test_sodium PRIVATE rocketnet)
    rocketnet_use_sodium(test_sodium)
    rocketnet_warning_floor(test_sodium)
    # Isolated parity oracle only: never installed or linked into the SDK.
    add_library(rocketnet_sodium_oracle SHARED EXCLUDE_FROM_ALL sodium/sodium.c)
    set_target_properties(rocketnet_sodium_oracle PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    if(ROCKETNET_DEV)
        add_library(rocketnet_test_support STATIC sdk/rocketnet_tests.cpp tests/c_caller.c)
        target_link_libraries(rocketnet_test_support PUBLIC rocketnet_dev)
    else()
        set(ROCKETNET_DEV0_TEST_SUPPORT_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/rocketnet_dev0_test_support.cpp")
        file(GENERATE OUTPUT "${ROCKETNET_DEV0_TEST_SUPPORT_SOURCE}" CONTENT
"#include <stddef.h>
#include <stdio.h>
#include \"rocketnet.h\"
int rocketnet_unit_test_count() { return 0; }
const char * rocketnet_unit_test_name( int index ) { (void)index; return 0; }
void rocketnet_unit_prepare() {}
int rocketnet_unit_run_named( const char * name ) { fprintf( stderr, \"unknown unit test %s\\n\", name ); return 2; }
int rocketnet_channels_test_count() { return 0; }
const char * rocketnet_channels_test_name( int index ) { (void)index; return 0; }
const char * rocketnet_channels_test_skipped_by( int index ) { (void)index; return 0; }
const char * rocketnet_channels_test_resolve( const char * name ) { return name; }
int rocketnet_channels_run_named( const char * name ) { (void)name; return 2; }
void rocketnet_channels_prepare( const char * name, void * (**malloc_function)( void * context, size_t bytes ), void (**free_function)( void * context, void * p ) ) { (void)name; (void)malloc_function; (void)free_function; }
void rocketnet_channels_prepare_log( const char * name ) { (void)name; }
")
        add_library(rocketnet_test_support STATIC "${ROCKETNET_DEV0_TEST_SUPPORT_SOURCE}" tests/c_caller.c)
        target_link_libraries(rocketnet_test_support PUBLIC rocketnet)
    endif()
    rocketnet_use_sodium(rocketnet_test_support)
    rocketnet_warning_floor(rocketnet_sodium_oracle)
    rocketnet_warning_floor(rocketnet_test_support)
    # The message layer's payload copy count (test_unit_unreliable_in_place.cpp)
    # and the other unit seams are ROCKETNET_DEV code: a production rocketnet
    # carries none of it.
    # Every tests/test_unit_<topic>.cpp registers with
    # REGISTER_UNIT_TEST from test_unit_registry.h and is built into ./bin/test.
    file( GLOB ROCKETNET_UNIT_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_unit_*.cpp" )
    # Caller-owned client I/O and test-scaffolding hooks are development-only.
    # Exclude only translation units whose every case depends on development
    # scaffolding; mixed files guard their dependent cases locally so their
    # production ABI, refusal, protocol, ring and lifecycle oracles remain registered.
    if(NOT ROCKETNET_DEV)
        set(ROCKETNET_DEV_ONLY_CLIENT_STEP_TEST_SOURCES
            tests/test_unit_client_io_transport.cpp
            tests/test_unit_client_receive_drop_counters.cpp
            tests/test_unit_client_receive_thread_quit.cpp
            tests/test_unit_destroy_before_completion.cpp
            tests/test_unit_destroy_disconnect.cpp
            tests/test_unit_public_not_released_counters.cpp
            tests/test_unit_send_room_query.cpp
            tests/test_unit_server_mass_disconnect.cpp
            tests/test_unit_server_receive_work.cpp
            tests/test_unit_transport_pins_ignored.cpp
            tests/test_unit_unreliable_send_memory_exhausted.cpp)
        list(TRANSFORM ROCKETNET_DEV_ONLY_CLIENT_STEP_TEST_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
        list(REMOVE_ITEM ROCKETNET_UNIT_TEST_SOURCES ${ROCKETNET_DEV_ONLY_CLIENT_STEP_TEST_SOURCES})
        set(ROCKETNET_DEV_ONLY_SCAFFOLD_TEST_SOURCES
            tests/test_unit_channel_receipts_reliable.cpp
            tests/test_unit_client_io_decrypt.cpp
            tests/test_unit_driver_create_out_of_memory.cpp
            tests/test_unit_endpoint.cpp
            tests/test_unit_half_open_session_unopened.cpp
            tests/test_unit_message_boundary_sizes.cpp
            tests/test_unit_standard_receiver_checks.cpp
            tests/test_unit_standard_resend_and_budget.cpp
            tests/test_unit_status_lifecycle_create_internal.cpp
            tests/test_unit_unreliable_promotion.cpp
            tests/test_unit_window_sequences.cpp
            tests/test_unit_xdp_replay_marks.cpp
            tests/test_unit_ack_apply_phase.cpp
            tests/test_unit_ack_block_walk.cpp
            tests/test_unit_ack_span_cost.cpp
            tests/test_unit_ack_stats.cpp
            tests/test_unit_api_polish.cpp
            tests/test_unit_channel_ordered.cpp
            tests/test_unit_client_memory_plan.cpp
            tests/test_unit_client_required_memory_validates.cpp
            tests/test_unit_connect_token_vectors.cpp
            tests/test_unit_connection_internal_error_counters.cpp
            tests/test_unit_dev_keys_warning.cpp
            tests/test_unit_dst_core.cpp
            tests/test_unit_finish_requires_start.cpp
            tests/test_unit_max_clients.cpp
            tests/test_unit_memory_plan_lifecycle.cpp
            tests/test_unit_platform_socket_hygiene.cpp
            tests/test_unit_portable_rx.cpp
            tests/test_unit_portable_tx.cpp
            tests/test_unit_public_connect_token.cpp
            tests/test_unit_public_link_simulator.cpp
            tests/test_unit_rng_lifecycle.cpp
            tests/test_unit_send_errnos.cpp
            tests/test_unit_send_pass_cost.cpp
            tests/test_unit_sequence_burn.cpp
            tests/test_unit_server_payload_capacity.cpp
            tests/test_unit_server_send_cap_fair.cpp
            tests/test_unit_server_serves_both_families.cpp
            tests/test_unit_shutdown_request_completion.cpp
            tests/test_unit_sim_schedules.cpp
            tests/test_unit_status_codes_reached.cpp
            tests/test_unit_table_churn_probe_bound.cpp
            tests/test_unit_unreliable_in_place.cpp
            tests/test_unit_xdp_frame.cpp)
        list(TRANSFORM ROCKETNET_DEV_ONLY_SCAFFOLD_TEST_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
        list(REMOVE_ITEM ROCKETNET_UNIT_TEST_SOURCES ${ROCKETNET_DEV_ONLY_SCAFFOLD_TEST_SOURCES})
    endif()
    # test_unit_driver_loopback.cpp compiles sdk/rocketnet_server_transport.cpp
    # into the suite, so its object goes first on the link line. lld-link loads
    # an archive member as soon as an earlier object references one of its
    # symbols, and the library's copy of the transport would then define every
    # transport symbol a second time; link.exe searches archives only after
    # every object, so it links in either order.
    set(ROCKETNET_UNIT_TRANSPORT_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_unit_driver_loopback.cpp")
    list(REMOVE_ITEM ROCKETNET_UNIT_TEST_SOURCES "${ROCKETNET_UNIT_TRANSPORT_SOURCE}")
    # Included by the loopback translation unit, which compiles the server
    # transport, so the transport-result cases can swap that transport's
    # receive_batch. Not a second translation unit.
    set(ROCKETNET_UNIT_TRANSPORT_RESULTS_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_unit_driver_results_checked.cpp")
    list(REMOVE_ITEM ROCKETNET_UNIT_TEST_SOURCES "${ROCKETNET_UNIT_TRANSPORT_RESULTS_SOURCE}")
    # Included by the same translation unit, so the stop-spread cases can
    # swap in a fake staged transport with a fixed staging.
    set(ROCKETNET_UNIT_TRANSPORT_STOP_SPREAD_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_unit_server_stop_spread.cpp")
    list(REMOVE_ITEM ROCKETNET_UNIT_TEST_SOURCES "${ROCKETNET_UNIT_TRANSPORT_STOP_SPREAD_SOURCE}")
    # The RIO fake-kernel overflow fixture is development instrumentation, not
    # a production-behavior unit case. A DEV=0 suite keeps every real unit case
    # and does not compile or link this seam.
    if(WIN32 AND NOT ROCKETNET_DEV)
        list(REMOVE_ITEM ROCKETNET_UNIT_TEST_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_unit_rio_overflow_seam.cpp")
    endif()
    set(ROCKETNET_TEST_CHANNELS_SOURCE tests/test_channels.cpp)
    if(NOT ROCKETNET_DEV)
        # This translation unit registers a caller-stepped client fixture as
        # well as compiling the fake server driver. Production tests link
        # directly against rocketnet with no test hook library.
        set(ROCKETNET_UNIT_TRANSPORT_SOURCE)
        set(ROCKETNET_TEST_CHANNELS_SOURCE)
    endif()
    # The floor canary with FMA code generation: x86-64 has no FMA in its
    # baseline, so the unit suite's canary passes there with or without the
    # floor. This build of it fuses a*b+c unless the floor holds, and runs as
    # soon as it links, so a build whose floor does not hold fails to build.
    # It runs where the build machine runs the target (not when cross
    # compiling) and needs a CPU with FMA (every fleet host has it).
    add_executable(test_fp_contract_fma tests/fp_contract_fma.cpp)
    if(MSVC)
        if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
            target_compile_options(test_fp_contract_fma PRIVATE /arch:AVX2)
        endif()
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$"
           AND (NOT APPLE OR NOT CMAKE_OSX_ARCHITECTURES OR CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64"))
        target_compile_options(test_fp_contract_fma PRIVATE -mfma)
    endif()
    # GCC contracts only when optimizing (Clang and clang-cl contract at -O0
    # as well), so without -O2 a GCC Debug build would pass with no floor.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(test_fp_contract_fma PRIVATE -O2)
    endif()
    string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" rocketnet_host_processor)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" rocketnet_target_processor)
    if(NOT CMAKE_CROSSCOMPILING AND rocketnet_host_processor STREQUAL rocketnet_target_processor)
        add_custom_command(TARGET test_fp_contract_fma POST_BUILD
            COMMAND test_fp_contract_fma
            VERBATIM)
    endif()
    add_executable(test ${ROCKETNET_UNIT_TRANSPORT_SOURCE} tests/test.cpp tests/echo_payload.cpp ${ROCKETNET_TEST_CHANNELS_SOURCE} ${ROCKETNET_UNIT_TEST_SOURCES})
    if(TARGET RocketNet::Uring)
        # the io_uring seam cases are built only where the driver is
        target_compile_definitions(test PRIVATE ROCKETNET_IO_URING=1)
    endif()
    # The counter check sequence audit (source_audit_counter_classes.cpp) reads the sdk
    # files it names, relative to the source directory. Which counters a test
    # observes is tools/check_counter_observed.py, from the build's own file set.
    set_property( SOURCE tests/source_audit_counter_classes.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    # The source-audit binary runs the repository text audits that used to be
    # unit cases: they read source, header and doc files through
    # ROCKETNET_SOURCE_DIR. It is a static gate: it reads files only, opens no
    # socket and starts no thread. CI runs it on a Linux leg beside
    # tools/check_client_server_words.py.
    add_executable(source_audit
        tests/source_audit_main.cpp
        tests/source_audit_client_counter_access.cpp
        tests/source_audit_client_server_say_messages.cpp
        tests/source_audit_config_env_names.cpp
        tests/source_audit_counter_classes.cpp
        tests/source_audit_example_send_safety.cpp
        tests/source_audit_functional_integrity.cpp
        tests/source_audit_platform_text.cpp
        tests/source_audit_sequence_buffers.cpp
        tests/source_audit_xdp_filter_host.cpp)
    file( GLOB ROCKETNET_EXAMPLE_MANIFEST_SOURCES CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.c" "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/backend/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/examples/backend/*.md"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/backend/go/main.go" "${CMAKE_CURRENT_SOURCE_DIR}/examples/backend/csharp/Backend/Program.cs"
        "${CMAKE_CURRENT_SOURCE_DIR}/docs/examples/*.md" )
    list( APPEND ROCKETNET_EXAMPLE_MANIFEST_SOURCES "docs/AGENTS.md" "README.md" "docs/GETTING-STARTED.md" "docs/CHANNELS.md" "docs/FLOWS.md" "docs/ERRORS-AND-LOGGING.md" )
    string( REPLACE ";" "|" ROCKETNET_EXAMPLE_MANIFEST_LIST "${ROCKETNET_EXAMPLE_MANIFEST_SOURCES}" )
    set_property( SOURCE tests/source_audit_example_send_safety.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\""
        "ROCKETNET_EXAMPLE_MANIFEST=\"${ROCKETNET_EXAMPLE_MANIFEST_LIST}\"" )
    set_property( SOURCE tests/source_audit_client_counter_access.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    set_property( SOURCE tests/source_audit_client_server_say_messages.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    set_property( SOURCE tests/source_audit_config_env_names.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    set_property( SOURCE tests/source_audit_xdp_filter_host.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    set_property( SOURCE tests/source_audit_sequence_buffers.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    set_property( SOURCE tests/source_audit_platform_text.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    # The empty-body audit reads every functional source, whatever binary or
    # platform builds it: the glob, not a hand list, so a new file is read.
    file( GLOB ROCKETNET_FUNCTIONAL_AUDIT_SOURCES CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/functional/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/tests/functional/*.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/functional/*.inc" )
    string( REPLACE ";" "|" ROCKETNET_FUNCTIONAL_AUDIT_LIST "${ROCKETNET_FUNCTIONAL_AUDIT_SOURCES}" )
    set_property( SOURCE tests/source_audit_functional_integrity.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\""
        "ROCKETNET_FUNCTIONAL_SOURCES=\"${ROCKETNET_FUNCTIONAL_AUDIT_LIST}\"" )
    target_compile_features(source_audit PRIVATE cxx_std_11)
    rocketnet_warning_floor(source_audit)
    target_link_libraries(source_audit PRIVATE rocketnet_test_support Threads::Threads)
    target_link_libraries(test PRIVATE rocketnet_test_support Threads::Threads)
    target_compile_features(test PRIVATE cxx_std_11)
    rocketnet_warning_floor(test)
    rocketnet_suite_stack(test)
    # The promotion case exercises the WIDE channel header (an index of 256 or
    # more) on channel 300, past the default build's cap, so this binary
    # compiles the SDK once more with ROCKETNET_MAX_CHANNELS=512 for every file
    # (the promotion rule: oversize unreliable sends promote to their reliable twin).
    # EXCLUDE_FROM_ALL: not part of the default build; built by name (`cmake --build build --target test_wide`).
    add_executable(test_wide EXCLUDE_FROM_ALL
        tests/test.cpp tests/test_channels.cpp tests/test_unit_unreliable_promotion.cpp tests/test_unit_channel_violation_counters.cpp
        sdk/rocketnet_tests.cpp tests/c_caller.c ${ROCKETNET_SOURCE} ${ROCKETNET_SODIUM_SOURCE})
    set_target_properties(test_wide PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
    add_dependencies(test_wide rocketnet_xdp_header)
    target_compile_definitions(test_wide PRIVATE ROCKETNET_MAX_CHANNELS=512
        $<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>)
    target_include_directories(test_wide PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/sdk"
        "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_features(test_wide PRIVATE cxx_std_11)
    target_compile_options(test_wide PRIVATE $<TARGET_PROPERTY:rocketnet,COMPILE_OPTIONS>)
    rocketnet_use_sodium(test_wide)
    rocketnet_warning_floor(test_wide)
    rocketnet_suite_stack(test_wide)
    target_link_libraries(test_wide PRIVATE Threads::Threads)
    # The SDK sources link their platform libraries, as the library targets do.
    if(APPLE)
        target_link_libraries(test_wide PRIVATE "-framework CoreFoundation")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        if(ROCKETNET_XDP)
            target_link_libraries(test_wide PRIVATE RocketNet::Bpf RocketNet::Xdp)
        endif()
        if(TARGET RocketNet::Uring)
            target_link_libraries(test_wide PRIVATE RocketNet::Uring)
            target_compile_definitions(test_wide PRIVATE ROCKETNET_IO_URING=1)
        endif()
    endif()
    # The message layer stressed at 1024 and at 10000 channels
    # (tests/test_channels_stress.cpp): one source, two binaries, each compiling
    # the SDK once more with its ROCKETNET_MAX_CHANNELS, as test_wide does at 512.
    # Neither is part of ./bin/test or the per-push tier, and both are
    # EXCLUDE_FROM_ALL (built by name); the nightly
    # .github/workflows/nightly-channels-stress.yml builds and runs both on
    # Linux, macOS and Windows.
    foreach(rocketnet_stress IN ITEMS "1024;1024" "10k;10000")
        list(GET rocketnet_stress 0 rocketnet_stress_name)
        list(GET rocketnet_stress 1 rocketnet_stress_channels)
        set(rocketnet_stress_target test_channels_${rocketnet_stress_name})
        add_executable(${rocketnet_stress_target} EXCLUDE_FROM_ALL
            tests/test_channels_stress.cpp ${ROCKETNET_SOURCE} ${ROCKETNET_SODIUM_SOURCE})
        set_target_properties(${rocketnet_stress_target} PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
        add_dependencies(${rocketnet_stress_target} rocketnet_xdp_header)
        # server stats: rocketnet_server_update_stats runs on the caller
        # inside rocketnet_server_transport_update, as in test_wide
        target_compile_definitions(${rocketnet_stress_target} PRIVATE ROCKETNET_MAX_CHANNELS=${rocketnet_stress_channels}
            $<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>)
        target_include_directories(${rocketnet_stress_target} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/sdk"
            "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_compile_features(${rocketnet_stress_target} PRIVATE cxx_std_11)
        target_compile_options(${rocketnet_stress_target} PRIVATE $<TARGET_PROPERTY:rocketnet,COMPILE_OPTIONS>)
        rocketnet_use_sodium(${rocketnet_stress_target})
        rocketnet_warning_floor(${rocketnet_stress_target})
        target_link_libraries(${rocketnet_stress_target} PRIVATE Threads::Threads)
        if(APPLE)
            target_link_libraries(${rocketnet_stress_target} PRIVATE "-framework CoreFoundation")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            if(ROCKETNET_XDP)
                target_link_libraries(${rocketnet_stress_target} PRIVATE RocketNet::Bpf RocketNet::Xdp)
            endif()
            if(TARGET RocketNet::Uring)
                target_link_libraries(${rocketnet_stress_target} PRIVATE RocketNet::Uring)
                target_compile_definitions(${rocketnet_stress_target} PRIVATE ROCKETNET_IO_URING=1)
            endif()
        endif()
    endforeach()
    # The endpoint's clock intercept (test_unit_endpoint.cpp): on Linux the
    # linker sends every call to the library's clock, rocketnet_platform_time,
    # from any object file of the test binary, to the test's counting wrapper.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ROCKETNET_DEV)
        target_link_options(test PRIVATE "-Wl,--wrap=rocketnet_platform_time")
    endif()
    # The key-wipe witness compiles the SDK key schedule, including <sodium.h>.
    # Give it the same selected sodium headers as the library on every OS.
    rocketnet_use_sodium(test)
    # The fixtures the unit cases check against, the connect token vectors and
    # the vendored Wycheproof files, are compiled into ./bin/test at build time
    # (cmake/EmbedTestFixtures.cmake), so no unit case reads a file at run time.
    # A change to a fixture or to the script regenerates the source.
    set(ROCKETNET_TEST_FIXTURES
        standard/vectors/connect_token_v3.json
        tests/wycheproof/chacha20_poly1305_test.json
        tests/wycheproof/x25519_test.json)
    set(ROCKETNET_TEST_FIXTURES_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/rocketnet_test_fixtures.cpp")
    string(REPLACE ";" "," ROCKETNET_TEST_FIXTURES_ARGUMENT "${ROCKETNET_TEST_FIXTURES}")
    list(TRANSFORM ROCKETNET_TEST_FIXTURES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/" OUTPUT_VARIABLE ROCKETNET_TEST_FIXTURE_FILES)
    add_custom_command(OUTPUT "${ROCKETNET_TEST_FIXTURES_SOURCE}"
        COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DOUTPUT=${ROCKETNET_TEST_FIXTURES_SOURCE}" "-DFIXTURES=${ROCKETNET_TEST_FIXTURES_ARGUMENT}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedTestFixtures.cmake"
        DEPENDS ${ROCKETNET_TEST_FIXTURE_FILES} cmake/EmbedTestFixtures.cmake
        COMMENT "Embedding the unit test fixtures"
        VERBATIM)
    target_sources(test PRIVATE "${ROCKETNET_TEST_FIXTURES_SOURCE}")
    # The one writer of standard/vectors/connect_token_v3.json: ./bin/connect_token_vectors
    # <path> mints the vectors from the generator the unit case checks
    # (tools/connect_token_vectors/main.cpp) and writes only the path given.
    add_executable(connect_token_vectors tools/connect_token_vectors/main.cpp)
    target_link_libraries(connect_token_vectors PRIVATE rocketnet_dev)
    target_compile_features(connect_token_vectors PRIVATE cxx_std_11)
    rocketnet_use_sodium(connect_token_vectors)
    rocketnet_warning_floor(connect_token_vectors)
    # test_unit_driver_loopback.cpp compiles sdk/rocketnet_server_transport.cpp,
    # which includes <sodium.h>: the vendored header, as the transport's own
    # targets see it (a host with no system libsodium, such as Windows, has no other)
    if(NOT ROCKETNET_USE_SYSTEM_SODIUM)
        set_property( SOURCE tests/test_unit_driver_loopback.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/sodium" )
    endif()
    # The XDP filter as host C (tests/xdp_host/): sdk/xdp/server_xdp.c,
    # compiled unchanged with the BPF build's defines behind a shadow include
    # directory of minimal kernel and libbpf headers, so the unit suite judges
    # its decisions with no kernel, no root and no BPF syscall
    # (test_unit_xdp_filter_host.cpp). The shim directory is on this one C
    # target's include path only. The filter is GNU C, so the target is built
    # for GCC or Clang on a non-Windows host; elsewhere the cases print
    # SKIPPED. It is built for either byte order: the shim takes the target's
    # (the kernel's <asm/byteorder.h> where present, else __BYTE_ORDER__), so
    # the big-endian legs run the filter cases on big-endian bytes.
    # ROCKETNET_XDP_FILTER_HOST_SOURCE names the filter source to compile; the
    # default is the shipped file, and another value is for reproducing a
    # historical filter.
    # Migrate only the former default in existing build caches; explicit
    # historical/custom filter sources keep their configured path.
    if(ROCKETNET_XDP_FILTER_HOST_SOURCE STREQUAL "${CMAKE_CURRENT_SOURCE_DIR}/server_xdp/server_xdp.c")
        unset(ROCKETNET_XDP_FILTER_HOST_SOURCE CACHE)
    endif()
    set(ROCKETNET_XDP_FILTER_HOST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/sdk/xdp/server_xdp.c" CACHE FILEPATH
        "XDP filter source the host-C unit target compiles")
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT WIN32)
        get_filename_component(ROCKETNET_XDP_FILTER_HOST_SOURCE_PATH "${ROCKETNET_XDP_FILTER_HOST_SOURCE}" ABSOLUTE)
        add_library(rocketnet_xdp_filter_host STATIC tests/xdp_host/server_xdp_host.c)
        set_source_files_properties(tests/xdp_host/server_xdp_host.c PROPERTIES
            OBJECT_DEPENDS "${ROCKETNET_XDP_FILTER_HOST_SOURCE_PATH}")
        target_include_directories(rocketnet_xdp_filter_host BEFORE PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/xdp_host" "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
        target_compile_definitions(rocketnet_xdp_filter_host PRIVATE __linux__ __BPF__
            "ROCKETNET_XDP_FILTER_SOURCE=\"${ROCKETNET_XDP_FILTER_HOST_SOURCE_PATH}\"")
        target_compile_options(rocketnet_xdp_filter_host PRIVATE -ffreestanding -ffp-contract=off)
        rocketnet_warning_floor(rocketnet_xdp_filter_host)
        target_link_libraries(test PRIVATE rocketnet_xdp_filter_host)
        target_compile_definitions(test PRIVATE ROCKETNET_XDP_FILTER_HOST=1)
        # the same filter for the xdp-replay trace check, at a replay window of
        # ROCKETNET_TLA_XDP_REPLAY_WINDOW sequences (sdk/rocketnet_xdp_limits.h),
        # so a walk of a few hundred steps reaches the drop rule
        set(ROCKETNET_TLA_XDP_REPLAY_WINDOW 2)
        add_library(rocketnet_xdp_filter_host_trace STATIC tests/xdp_host/server_xdp_host.c)
        target_include_directories(rocketnet_xdp_filter_host_trace BEFORE PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/xdp_host" "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
        target_compile_definitions(rocketnet_xdp_filter_host_trace PRIVATE __linux__ __BPF__
            "ROCKETNET_XDP_FILTER_SOURCE=\"${ROCKETNET_XDP_FILTER_HOST_SOURCE_PATH}\""
            ROCKETNET_TLA_XDP_REPLAY_WINDOW=${ROCKETNET_TLA_XDP_REPLAY_WINDOW})
        target_compile_options(rocketnet_xdp_filter_host_trace PRIVATE -ffreestanding -ffp-contract=off)
        rocketnet_warning_floor(rocketnet_xdp_filter_host_trace)
    else()
        message(STATUS "XDP filter host-C target not built: needs GCC or Clang on a non-Windows host")
    endif()
    # Functional-tier binaries (docs/BUILDING.md, "Test binaries and their tiers"):
    # test_lifecycle, test_production_client_lifecycle, test_transport,
    # test_transport_control,
    # test_xdp, test_xdp_filter, test_msgx and test_iocp open real sockets,
    # start threads, sleep or read the wall clock, so none of them is a unit
    # test. ./bin/functional runs test_transport_control and
    # the platform's transport binary (the execs table in tests/functional/main.cpp's
    # main); CI runs test_lifecycle and test_transport in steps named
    # "Functional: ...".
    foreach(test_target test_lifecycle)
        add_executable(${test_target} tests/${test_target}.cpp)
        target_include_directories(${test_target} PRIVATE tests)
        target_link_libraries(${test_target} PRIVATE rocketnet)
        rocketnet_warning_floor(${test_target})
    endforeach()
    if(NOT ROCKETNET_DEV)
        add_executable(test_production_client_lifecycle tests/functional/production_client_lifecycle.cpp)
        target_link_libraries(test_production_client_lifecycle PRIVATE rocketnet)
        rocketnet_warning_floor(test_production_client_lifecycle)
    endif()
    # Real platform behavior against the selected DEV mode, without test hooks.
    add_executable(test_platform_primitives tests/functional/platform_primitives.cpp)
    target_compile_definitions(test_platform_primitives PRIVATE ROCKETNET_PLATFORM_PRIMITIVES_STANDALONE=1)
    target_link_libraries(test_platform_primitives PRIVATE rocketnet Threads::Threads)
    rocketnet_warning_floor(test_platform_primitives)
    add_executable(test_transport tests/test_driver.cpp)
    target_include_directories(test_transport PRIVATE tests)
    target_link_libraries(test_transport PRIVATE rocketnet)
    rocketnet_warning_floor(test_transport)
    # The wide fill's cases (tests/wide_fill_cases.cpp, run by
    # tests/test_wide_fill_main.cpp): the game's job threads filling clients
    # at once, so a functional-tier binary of its own, outside the unit suite
    # (which starts no thread). No socket (the development loopback driver),
    # no real time. CI runs it in the functional legs and under tsan.
    if(ROCKETNET_DEV)
        add_executable(test_wide_fill tests/test_wide_fill_main.cpp tests/wide_fill_cases.cpp)
        target_include_directories(test_wide_fill PRIVATE tests)
        target_link_libraries(test_wide_fill PRIVATE rocketnet_dev Threads::Threads)
        rocketnet_use_sodium(test_wide_fill)
        rocketnet_warning_floor(test_wide_fill)
    endif()
    # Compiles the server transport itself and runs on development keys, so it needs the development library.
    add_executable(test_transport_control tests/test_transport_control.cpp)
    target_include_directories(test_transport_control PRIVATE tests)
    target_link_libraries(test_transport_control PRIVATE rocketnet_dev)
    rocketnet_use_sodium(test_transport_control)
    rocketnet_warning_floor(test_transport_control)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ROCKETNET_XDP)
        # rocketnet_config.cpp is the one body of rocketnet_config_parse_int_value.
        # ROCKETNET_CONFIG_PARSE_ONLY compiles only that parser out of the file.
        add_executable(test_xdp tests/test_xdp.cpp sdk/rocketnet_server_socket_linux.cpp sdk/rocketnet_gateway_netlink_linux.cpp
            sdk/rocketnet.cpp sdk/rocketnet_config.cpp sdk/rocketnet_platform.cpp sdk/rocketnet_address.cpp sdk/rocketnet_hash.cpp ${ROCKETNET_SODIUM_SOURCE})
        add_dependencies(test_xdp rocketnet_xdp_header)
        target_compile_definitions(test_xdp PRIVATE ROCKETNET_CONFIG_PARSE_ONLY
            $<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>)
        target_include_directories(test_xdp PRIVATE sdk "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_compile_features(test_xdp PRIVATE cxx_std_11)
        target_compile_options(test_xdp PRIVATE $<TARGET_PROPERTY:rocketnet,COMPILE_OPTIONS>)
        rocketnet_use_sodium(test_xdp)
        target_link_libraries(test_xdp PRIVATE RocketNet::Bpf RocketNet::Xdp Threads::Threads)
        rocketnet_warning_floor(test_xdp)
        if(ROCKETNET_XDP_LEGACY_LIBBPF)
            add_executable(test_xdp_compat tests/test_xdp_compat.cpp)
            target_include_directories(test_xdp_compat PRIVATE sdk "${ROCKETNET_Bpf_INCLUDE_DIR}")
            target_compile_definitions(test_xdp_compat PRIVATE ROCKETNET_XDP_LEGACY_LIBBPF=1)
            target_compile_features(test_xdp_compat PRIVATE cxx_std_11)
            rocketnet_warning_floor(test_xdp_compat)
        endif()
        # test_xdp_filter loads server_xdp.o, the object the library embeds
        # (cmake/EmbedXdp.cmake), and runs crafted frames through it with
        # BPF_PROG_TEST_RUN (root or CAP_BPF + CAP_NET_ADMIN to run).
        if(ROCKETNET_BPF_CLANG)
            set(ROCKETNET_XDP_FILTER_OBJECT "${ROCKETNET_XDP_OBJECT}")
            add_executable(test_xdp_filter tests/test_xdp_filter.cpp)
            add_dependencies(test_xdp_filter rocketnet_xdp_header)
            # xdp_on_link_reply_reaches_the_client runs bin/server and bin/client
            if(TARGET server AND TARGET client)
                add_dependencies(test_xdp_filter server client)
            endif()
            target_compile_definitions(test_xdp_filter PRIVATE
                "ROCKETNET_XDP_FILTER_OBJECT=\"${ROCKETNET_XDP_FILTER_OBJECT}\"")
            target_include_directories(test_xdp_filter PRIVATE sdk)
            target_compile_features(test_xdp_filter PRIVATE cxx_std_11)
            target_link_libraries(test_xdp_filter PRIVATE RocketNet::Bpf RocketNet::Xdp)
            rocketnet_warning_floor(test_xdp_filter)
        else()
            # The configure message above explains why the object is absent.
        endif()
    endif()
    if(APPLE)
        add_executable(test_msgx tests/test_msgx.cpp)
        target_link_libraries(test_msgx PRIVATE rocketnet_dev)
        rocketnet_warning_floor(test_msgx)
    endif()
    if(WIN32)
        # Isolate the test-instrumented transports: never link another copy from
        # the production archive. Only their ordinary runtime dependencies
        # enter. The IOCP and RIO fault seams are ROCKETNET_DEV code.
        # rocketnet_config.cpp is the one body of rocketnet_config_parse_int_value.
        # ROCKETNET_CONFIG_PARSE_ONLY compiles only that parser out of the file.
        # rocketnet_protocol.cpp is the one body of rocketnet_prefilter_check,
        # which the worker receive prefilter (rocketnet_receive_prefilter.h) calls;
        # rocketnet_ack.cpp holds the ack block builder that file links to.
        add_executable(test_iocp tests/test_iocp.cpp sdk/rocketnet_server_iocp_windows.cpp sdk/rocketnet_server_rio_windows.cpp
            sdk/rocketnet.cpp sdk/rocketnet_config.cpp sdk/rocketnet_platform.cpp sdk/rocketnet_address.cpp sdk/rocketnet_hash.cpp sdk/rocketnet_protocol.cpp sdk/rocketnet_ack.cpp sdk/rocketnet_send_gather.cpp ${ROCKETNET_SODIUM_SOURCE})
        target_compile_definitions(test_iocp PRIVATE ROCKETNET_CONFIG_PARSE_ONLY
            $<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>)
        target_include_directories(test_iocp PRIVATE sdk)
        target_compile_features(test_iocp PRIVATE cxx_std_11)
        target_compile_options(test_iocp PRIVATE $<TARGET_PROPERTY:rocketnet,COMPILE_OPTIONS>)
        rocketnet_use_sodium(test_iocp)
        target_link_libraries(test_iocp PRIVATE Threads::Threads)
        rocketnet_warning_floor(test_iocp)
        # Every case fails on purpose, so it never runs as a suite: ci.yml's
        # Windows leg (c) runs each case under a deadline (suite_no_dialogs).
        add_executable(windows_no_dialogs tests/windows_no_dialogs.cpp)
        target_include_directories(windows_no_dialogs PRIVATE tests sdk)
        rocketnet_warning_floor(windows_no_dialogs)
        if(NOT ROCKETNET_DEV)
            # The same source has a DEV=0-only main that uses ordinary IOCP and
            # RIO constructors, real loopback datagrams and bounded shutdown.
            # It links the production archive and cannot see any fault control.
            add_executable(test_windows_transports_production tests/test_iocp.cpp)
            target_include_directories(test_windows_transports_production PRIVATE tests)
            target_link_libraries(test_windows_transports_production PRIVATE rocketnet Threads::Threads)
            target_compile_features(test_windows_transports_production PRIVATE cxx_std_11)
            rocketnet_warning_floor(test_windows_transports_production)
        endif()
    endif()
    file( GLOB ROCKETNET_CHANNEL_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/functional/channel_*.cpp" )
    # The corpus-consistency cases read tests/pcapng and tests/fuzz/corpus
    # through the source directory (functional and functional_production).
    set_property( SOURCE tests/functional/corpus_consistency.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" )
    add_executable(functional
        tests/functional/main.cpp
        tests/functional/unit_case_memory.cpp
        tests/functional/rocketnet_functional_tests.cpp
        tests/functional/platform_primitives.cpp
        tests/functional/server_receive_backlog.cpp
        tests/functional/server_receive_low_tick.cpp
        tests/functional/receive_latency.cpp
        tests/functional/lifecycle_driver.cpp
        tests/functional/cpp_transports.cpp
        tests/functional/live_matrix.cpp
        tests/functional/windows_socket_errors.cpp
        tests/functional/windows_connreset.cpp
        tests/functional/windows_lifecycle_stress.cpp
        tests/functional/environment_wiring.cpp
        tests/functional/posix_hard_killed_client.cpp
        tests/functional/posix_lifecycle_stress.cpp
        tests/functional/posix_socket_errors.cpp
        tests/functional/server_bind_address.cpp
        tests/functional/server_datagram_hooks.cpp
        tests/functional/corpus_consistency.cpp
        tests/functional/shared_library_tokens.cpp
        tests/functional/loopback_hub_shared_objects.cpp
        tests/functional/loopback_latency.cpp
        tests/functional/process_thread_counts.cpp
        tests/functional/session_reconnect_isolation.cpp
        tests/functional/destroy_early_keep.cpp
        tests/functional/disconnect_reasons_real.cpp
        tests/functional/production_paths.cpp
        tests/functional/client_io_threaded.cpp
        tests/functional/ack_apply_threads.cpp
        ${ROCKETNET_CHANNEL_TEST_SOURCES})
    target_link_libraries(functional PRIVATE rocketnet_dev Threads::Threads)
    rocketnet_warning_floor(functional)
    rocketnet_suite_stack(functional)
    add_dependencies(functional rocketnet_shared rocketnet_shared_dev)
    target_compile_definitions(functional PRIVATE
        "ROCKETNET_DEV_LIBRARY_PATH=\"$<TARGET_FILE:rocketnet_shared_dev>\""
        "ROCKETNET_RELEASE_LIBRARY_PATH=\"$<TARGET_FILE:rocketnet_shared>\""
        ROCKETNET_FUNCTIONAL_RELEASE_LIBRARY_IS_DEV=$<BOOL:${ROCKETNET_DEV}>)
    # the bundled-RNG descriptor case runs only on the pinned vendor sodium
    if(ROCKETNET_USE_SYSTEM_SODIUM)
        target_compile_definitions(functional PRIVATE ROCKETNET_USE_SYSTEM_SODIUM=1)
    endif()
    set_property(TARGET functional APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:rocketnet_shared>")
    # test_loopback_hub_two_shared_objects (tests/functional/loopback_hub_shared_objects.cpp):
    # the library built into two separate shared objects, a server module and a
    # client module, each linking its own static copy of rocketnet_dev and
    # exporting only its loopback_hub_*_module_ entry points, loaded through the
    # operating system loader and connected through one loopback hub. On
    # Windows each module is a DLL that exports what its source marks
    # __declspec(dllexport), loaded with LoadLibrary; on Linux the static
    # library's symbols are kept local (--exclude-libs) and on macOS only the
    # entry points are exported, each loaded with dlopen.
    foreach(side IN ITEMS server client)
        add_library(loopback_hub_${side}_module MODULE tests/functional/loopback_hub_${side}_module.cpp)
        target_link_libraries(loopback_hub_${side}_module PRIVATE rocketnet_dev Threads::Threads)
        target_include_directories(loopback_hub_${side}_module PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/functional")
        target_compile_features(loopback_hub_${side}_module PRIVATE cxx_std_11)
        set_target_properties(loopback_hub_${side}_module PROPERTIES
            C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
        rocketnet_warning_floor(loopback_hub_${side}_module)
        if(APPLE)
            target_link_options(loopback_hub_${side}_module PRIVATE "LINKER:-exported_symbol,_loopback_hub_${side}_module_*")
        elseif(NOT WIN32)
            target_link_options(loopback_hub_${side}_module PRIVATE "LINKER:--exclude-libs,ALL")
        endif()
        add_dependencies(functional loopback_hub_${side}_module)
    endforeach()
    target_compile_definitions(functional PRIVATE
        "ROCKETNET_LOOPBACK_HUB_SERVER_MODULE_PATH=\"$<TARGET_FILE:loopback_hub_server_module>\""
        "ROCKETNET_LOOPBACK_HUB_CLIENT_MODULE_PATH=\"$<TARGET_FILE:loopback_hub_client_module>\"")
    if(CMAKE_DL_LIBS)
        target_link_libraries(functional PRIVATE ${CMAKE_DL_LIBS})
    endif()
    target_compile_features(functional PRIVATE cxx_std_11)
    add_dependencies(functional test)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_dependencies(functional test_transport_control)
        if(ROCKETNET_XDP)
            add_dependencies(functional test_xdp)
        endif()
    elseif(APPLE)
        add_dependencies(functional test_msgx test_transport_control)
    elseif(WIN32)
        add_dependencies(functional test_iocp test_transport_control)
    else()
        add_dependencies(functional test_transport_control)
    endif()
    # functional_production: the production-library functional executable.
    # Built only in a production build (ROCKETNET_DEV=OFF), where the
    # `rocketnet` target is the production (ROCKETNET_DEV=0) library; it
    # links that library, never rocketnet_dev. In a development build the
    # production library is not in the tree (rocketnet and rocketnet_shared
    # are then development libraries), so the target is not created there;
    # CI creates it on the Linux, macOS and Windows Release rows.
    # Excluded from functional_production, by source file, because the case
    # needs development scaffolding (never by weakening a case):
    #   tests/functional/channel_*.cpp (in-memory network simulator/lossy link)
    #   tests/functional/environment_wiring.cpp (development env/simulator cases)
    #   tests/functional/shared_library_tokens.cpp (development-token minting)
    #   tests/functional/process_thread_counts.cpp (development server secret)
    #   tests/functional/posix_hard_killed_client.cpp (platform test seams)
    #   tests/functional/windows_socket_errors.cpp (server/client transport test seams)
    #   tests/functional/windows_lifecycle_stress.cpp (Windows SDK resource ledger, ROCKETNET_DEV on Windows)
    #   tests/functional/ack_apply_threads.cpp (the ack layer's internal calls)
    # The four Windows connreset iocp_plain cases also require development-only
    # USO/URO force flags; production retains the ordinary IOCP cases instead.
    # and, in tests/functional/rocketnet_functional_tests.cpp, the registry entries
    # for those files plus test_client_ipv4_without_ipv6_stack (ipv6 test
    # seam), test_server_handshake_deadline_from_config (internal client
    # protocol test filter) and test_public_client_server_queries,
    # test_public_client_reads_server_disconnected,
    # test_two_address_token_connects_over_ipv4 and
    # test_unroutable_ipv6_falls_back_to_ipv4 and
    # test_server_msgx_dual_stack_both_families_connect (published development keys),
    # and the Linux send-error cases
    # test_gso_client_transport_wire_ipv4, test_gso_client_transport_wire_ipv6,
    # test_gso_client_transport_wire_plain, test_gso_client_transport_wire_gro,
    # test_gso_client_transport_wire_gro_simulated,
    # test_gso_shutdown_send_interruptions, test_gso_transport_held_receive_view,
    # test_gso_transport_linux_sendmmsg_errors, test_gso_transport_linux_recvmmsg_errors,
    # test_io_uring_transport_linux_receive_cqe_errors,
    # test_io_uring_transport_linux_send_cqe_errors,
    # test_gso_server_refuses_explicit_port_in_use,
    # test_uring_server_refuses_explicit_port_in_use,
    # test_xdp_transport_linux_receive_weather_ipv4 and
    # test_xdp_transport_linux_receive_weather_ipv6, the xdp hard-killed
    # cells test_posix_hard_killed_client_xdp_ipv4_client_portable,
    # test_posix_hard_killed_client_xdp_ipv6_client_portable,
    # test_posix_send_to_closed_port_xdp_ipv4_client_portable,
    # test_posix_send_to_closed_port_xdp_ipv6_client_portable,
    # test_posix_client_server_gone_xdp_ipv4_client_portable and
    # test_posix_client_server_gone_xdp_ipv6_client_portable (their body is
    # tests/functional/posix_hard_killed_client.cpp), and
    # test_loopback_transport_live_message_matrix_late_probes (the development
    # link simulator; the ordinary live matrix remains in production), and
    # test_client_destroy_early_threaded_keeps_then_frees and
    # test_server_destroy_early_threaded_keeps_then_frees (their body is
    # tests/functional/destroy_early_keep.cpp, which this executable does not
    # compile). The stall-destroy tail of test_server_uring_probe is omitted
    # here because it calls rocketnet_server_uring_test_stall_destroy and
    # rocketnet_server_uring_test_resume_stop; the rest of that case runs.
    # Every other functional case runs here through the production
    # shim in tests/functional/harness.inc (test-owned production keys minted with
    # rocketnet_write_production_connect_token), so the portable transport
    # and each native transport the OS builds (gso/io_uring on Linux, msgx
    # on macOS, iocp/rio on Windows) execute against the shipped library.
    if(NOT ROCKETNET_DEV)
        set(ROCKETNET_FUNCTIONAL_PRODUCTION_SHIM_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/rocketnet_functional_production_shim.h")
        file(GENERATE OUTPUT "${ROCKETNET_FUNCTIONAL_PRODUCTION_SHIM_HEADER}" CONTENT
"#pragma once\n#include \"rocketnet.h\"\n#include \"rocketnet_layers.h\"\n#include \"rocketnet_connect_token.h\"\n#include <stddef.h>\n#include <stdint.h>\nvoid rocketnet_functional_production_server_config( struct rocketnet_server_transport_config_t * config );\nenum rocketnet_status_t rocketnet_functional_production_write_token( const char * server_address_string, uint64_t client_id, uint64_t current_timestamp, uint8_t * connect_token, size_t connect_token_bytes );\nenum rocketnet_status_t rocketnet_functional_production_create_token( const char * server_address_ipv4, const char * server_address_ipv6, int expire_seconds, int timeout_seconds, uint64_t client_id, uint64_t protocol_id, uint64_t unix_timestamp, const uint8_t * user_data, char * connect_token );\nextern const uint8_t rocketnet_functional_production_server_key[32];\n#define rocketnet_server_transport_dev_config rocketnet_functional_production_server_config\n#define rocketnet_write_test_connect_token rocketnet_functional_production_write_token\n#define rocketnet_create_dev_connect_token rocketnet_functional_production_create_token\n#define rocketnet_dev_server_key rocketnet_functional_production_server_key\n#define rocketnet_platform_set_ipv6_socket_available_for_testing( x ) ((void)0)\n")
        add_executable(functional_production
            tests/functional/main.cpp
            tests/functional/rocketnet_functional_tests.cpp
            tests/functional/platform_primitives.cpp
            tests/functional/server_receive_backlog.cpp
            tests/functional/server_receive_low_tick.cpp
            tests/functional/receive_latency.cpp
            tests/functional/lifecycle_driver.cpp
            tests/functional/cpp_transports.cpp
            tests/functional/live_matrix.cpp
            tests/functional/windows_connreset.cpp
            tests/functional/posix_lifecycle_stress.cpp
            tests/functional/posix_socket_errors.cpp
            tests/functional/server_bind_address.cpp
            tests/functional/server_datagram_hooks.cpp
            tests/functional/corpus_consistency.cpp
            tests/functional/session_reconnect_isolation.cpp
            tests/functional/disconnect_reasons_real.cpp
            tests/functional/production_paths.cpp
            tests/functional/client_io_threaded.cpp)
        target_link_libraries(functional_production PRIVATE rocketnet Threads::Threads)
        rocketnet_use_sodium(functional_production)
        rocketnet_warning_floor(functional_production)
        rocketnet_suite_stack(functional_production)
        target_compile_features(functional_production PRIVATE cxx_std_11)
        if(MSVC)
            target_compile_options(functional_production PRIVATE "/FI${ROCKETNET_FUNCTIONAL_PRODUCTION_SHIM_HEADER}")
        else()
            target_compile_options(functional_production PRIVATE "-include" "${ROCKETNET_FUNCTIONAL_PRODUCTION_SHIM_HEADER}")
        endif()
    endif()
endif()
if(ROCKETNET_BUILD_TOOLS)
    add_executable(soak tests/soak/soak.c)
    add_executable(load tests/load/load.c)
    add_executable(load_split tests/load/load_split.c)
    # the load harness census self-test (tools/test_load_census.c): a
    # functional test of the OS census, run per commit (ci.yml functional leg)
    add_executable(test_load_census tools/test_load_census.c)
    target_link_libraries(test_load_census PRIVATE Threads::Threads)
    rocketnet_warning_floor(test_load_census)
    add_executable(soak_sim tests/soak/soak_sim.cpp)
    # The server transport hardening load (docs/HARDEN_LOAD.md): a bench tool.
    # enkiTS (tests/load/enkiTS/README.md) runs the space frame shape's jobs:
    # tests only, never linked into the SDK. It is vendored unmodified, so it is
    # a system include and its one source is built without rocketnet's strict
    # conversion set (its sign conversions are upstream's, in a test tool), and
    # without gcc's refusal of atomic_thread_fence under -fsanitize=thread
    add_executable(harden_load tests/load/harden_load.cpp tests/load/enkiTS/TaskScheduler.cpp)
    target_compile_features(harden_load PRIVATE cxx_std_11)
    target_include_directories(harden_load SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/load/enkiTS")
    # by compiler id: clang-cl is Clang with MSVC true, and takes these too
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(tests/load/enkiTS/TaskScheduler.cpp PROPERTIES COMPILE_OPTIONS "-Wno-sign-conversion;-Wno-conversion")
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            set_property(SOURCE tests/load/enkiTS/TaskScheduler.cpp APPEND PROPERTY COMPILE_OPTIONS "-Wno-tsan")
        endif()
    endif()
    # The deterministic simulation harness (docs/DST.md): one seed drives N
    # clients and a server over the in-memory wire, no socket and no clock.
    add_executable(dst tests/dst.cpp)
    target_link_libraries(dst PRIVATE rocketnet_dev)
    rocketnet_use_sodium(dst)
    target_compile_features(dst PRIVATE cxx_std_11)
    # The TLA+ trace harness (proofs/tla/README-TraceCheck.md): a seeded walk
    # of a layer's code writes its trace for TLC. Each layer is one file,
    # tests/tla_trace_<layer>.cpp, that registers itself. tla_trace takes
    # every such file. Each layer also has a plant binary of its own,
    # tla_trace_plant_<layer>, of that one file compiled with
    # ROCKETNET_TLA_PLANT: the file then includes its own code with its
    # plant, in place of the library's, so one layer's plant never touches
    # another's trace. Every trace target compiles with the library's own
    # private definitions, include directories and options (ROCKETNET_IO_URING,
    # ROCKETNET_XDP, generated/, the floating-point floor), so a planted copy
    # of library code is the code the library builds.
    function(rocketnet_tla_trace_target target)
        target_compile_definitions(${target} PRIVATE $<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>)
        target_include_directories(${target} BEFORE PRIVATE $<TARGET_PROPERTY:rocketnet_dev,INCLUDE_DIRECTORIES>)
        target_compile_options(${target} PRIVATE $<TARGET_PROPERTY:rocketnet_dev,COMPILE_OPTIONS>)
        if(TARGET rocketnet_xdp_header)
            add_dependencies(${target} rocketnet_xdp_header)
        endif()
        target_link_libraries(${target} PRIVATE rocketnet_dev)
        # the XDP filter as host C, where it is built: the xdp-replay layer
        # runs its packets through the shipped filter, at the trace's window
        if(TARGET rocketnet_xdp_filter_host_trace)
            target_link_libraries(${target} PRIVATE rocketnet_xdp_filter_host_trace)
            target_compile_definitions(${target} PRIVATE ROCKETNET_XDP_FILTER_HOST=1
                ROCKETNET_TLA_XDP_REPLAY_WINDOW=${ROCKETNET_TLA_XDP_REPLAY_WINDOW})
        endif()
        rocketnet_use_sodium(${target})
        rocketnet_warning_floor(${target})
        target_compile_features(${target} PRIVATE cxx_std_11)
        if(TARGET RocketNet::Uring)
            # the io_uring layers walk the queue modules, which call liburing
            target_link_libraries(${target} PRIVATE RocketNet::Uring)
        endif()
    endfunction()
    file(GLOB ROCKETNET_TLA_TRACE_LAYERS CONFIGURE_DEPENDS tests/tla_trace_*.cpp)
    add_executable(tla_trace tests/tla_trace.cpp ${ROCKETNET_TLA_TRACE_LAYERS})
    rocketnet_tla_trace_target(tla_trace)
    set(ROCKETNET_TLA_TRACE_PLANTS "")
    foreach(layer_file IN LISTS ROCKETNET_TLA_TRACE_LAYERS)
        get_filename_component(layer_stem "${layer_file}" NAME_WE)
        string(REPLACE "tla_trace_" "tla_trace_plant_" plant_target "${layer_stem}")
        add_executable(${plant_target} tests/tla_trace.cpp "${layer_file}")
        target_compile_definitions(${plant_target} PRIVATE ROCKETNET_TLA_PLANT=1)
        rocketnet_tla_trace_target(${plant_target})
        list(APPEND ROCKETNET_TLA_TRACE_PLANTS ${plant_target})
    endforeach()
    # the library's own definitions, which tools/tla_trace_check.py compares
    # with the CONFIG line every trace binary prints
    file(GENERATE OUTPUT "$<TARGET_FILE_DIR:tla_trace>/tla_trace_config.txt"
        CONTENT "$<JOIN:$<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>,\n>\n")
    # cmake --build build --target tla_trace_all builds the harness and every plant
    add_custom_target(tla_trace_all DEPENDS tla_trace ${ROCKETNET_TLA_TRACE_PLANTS})
    add_executable(keygen tools/keygen.cpp)
    add_executable(transport_memory benchmarks/transport_memory.cpp)
    add_executable(client_main_thread_cost benchmarks/client_main_thread_cost.cpp)
    add_executable(instruction_count benchmarks/instruction_count.cpp)
    add_executable(ack_block_build_cost benchmarks/ack_block_build_cost.cpp)
    # One unit of the handshake work budget (benchmarks/handshake_cost.cpp): the
    # measured cost behind the handshakes_per_update default.
    add_executable(handshake_cost benchmarks/handshake_cost.cpp)
    target_compile_features(handshake_cost PRIVATE cxx_std_11)
    rocketnet_use_sodium(handshake_cost)
    # A connection request on the receive path, the transport's one lookup then
    # process_received (benchmarks/request_lookup_cost.cpp).
    add_executable(request_lookup_cost benchmarks/request_lookup_cost.cpp)
    target_compile_features(request_lookup_cost PRIVATE cxx_std_11)
    rocketnet_use_sodium(request_lookup_cost)
    # Benchmark-only fake-client traffic source. It is Linux/XDP-only, is not
    # installed, and reaches no shipped SDK/API surface. The required .c path
    # is compiled as C++ so it can compose the private protocol and AF_XDP
    # compatibility layers without copying either implementation.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ROCKETNET_XDP)
        set_source_files_properties(tools/xdp_packet_blaster.c PROPERTIES LANGUAGE CXX)
        add_executable(xdp_packet_blaster tools/xdp_packet_blaster.c)
        target_compile_features(xdp_packet_blaster PRIVATE cxx_std_11)
        target_include_directories(xdp_packet_blaster PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/tools"
            "${CMAKE_CURRENT_SOURCE_DIR}/sdk"
            "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_compile_definitions(xdp_packet_blaster PRIVATE $<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>)
        target_compile_options(xdp_packet_blaster PRIVATE $<TARGET_PROPERTY:rocketnet_dev,COMPILE_OPTIONS>)
        target_link_libraries(xdp_packet_blaster PRIVATE rocketnet_dev RocketNet::Bpf RocketNet::Xdp Threads::Threads)
        rocketnet_use_sodium(xdp_packet_blaster)
        rocketnet_warning_floor(xdp_packet_blaster)
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        add_custom_target(test_xdp_packet_blaster
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_xdp_packet_blaster.py"
                "$<TARGET_FILE:xdp_packet_blaster>" "${CMAKE_CURRENT_SOURCE_DIR}/tools/xdp_packet_blaster_cases.json"
            DEPENDS xdp_packet_blaster
            VERBATIM)
    endif()
    # benchmarks/transport_fill.cpp and benchmarks/lease_cost.cpp are built by hand
    # against each candidate's static library (benchmarks/transport_fill.md,
    # benchmarks/lease_cost.py), so neither is a target here.
    # The worst-case receive update (benchmarks/server_receive_cost.cpp): the bench
    # compiles sdk/rocketnet_server_transport.cpp into itself, as the unit
    # suite's loopback case does, to put a capture receive in front of the
    # loopback transport, so it takes the library's definitions and goes first
    # on the link line.
    add_executable(server_receive_cost benchmarks/server_receive_cost.cpp)
    target_link_libraries(server_receive_cost PRIVATE rocketnet_dev)
    target_compile_definitions(server_receive_cost PRIVATE $<TARGET_PROPERTY:rocketnet_dev,COMPILE_DEFINITIONS>)
    target_compile_features(server_receive_cost PRIVATE cxx_std_11)
    rocketnet_use_sodium(server_receive_cost)
    # The server's update with the bar's ack shape (benchmarks/server_update_ack_cost.cpp):
    # public API, loopback, simulated time; counts update's instructions and cycles.
    add_executable(server_update_ack_cost benchmarks/server_update_ack_cost.cpp)
    target_link_libraries(server_update_ack_cost PRIVATE rocketnet)
    target_compile_features(server_update_ack_cost PRIVATE cxx_std_11)
    rocketnet_use_sodium(server_update_ack_cost)
    target_link_libraries(keygen PRIVATE rocketnet)
    # One client's per-frame cost on the game thread against a real server
    # (benchmarks/client_frame_time.md). It links the library a game ships,
    # rocketnet (configure with ROCKETNET_DEV=OFF to measure production), and
    # its hooks file defines the mutex and wake calls the library makes, so
    # the library's references bind to the counting versions.
    add_executable(client_frame_time benchmarks/client_frame_time.cpp benchmarks/client_frame_time_hooks.c)
    target_link_libraries(client_frame_time PRIVATE rocketnet Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_features(client_frame_time PRIVATE cxx_std_11)
    if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
        # its crypto line reads __builtin_cpu_supports, which reads __cpu_model
        # from compiler-rt's builtins; clang names that library on its own link
        # line and clang-cl's lld-link does not, so name it from clang's own
        # resource directory, as the AddressSanitizer runtime is named above
        execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-resource-dir
            OUTPUT_VARIABLE ROCKETNET_CLANG_CL_RESOURCE_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
        target_link_libraries(client_frame_time PRIVATE "${ROCKETNET_CLANG_CL_RESOURCE_DIR}/lib/windows/clang_rt.builtins-x86_64.lib")
    endif()
    foreach(tool soak load load_split harden_load soak_sim transport_memory client_main_thread_cost ack_block_build_cost handshake_cost request_lookup_cost)
        target_link_libraries(${tool} PRIVATE rocketnet_dev)
    endforeach()
    target_link_libraries(instruction_count PRIVATE rocketnet_dev)
    target_compile_features(instruction_count PRIVATE cxx_std_11)
    if(CMAKE_BUILD_TYPE)
        target_compile_definitions(instruction_count PRIVATE "ROCKETNET_BUILD_TYPE=\"${CMAKE_BUILD_TYPE}\"")
    endif()
    rocketnet_use_sodium(instruction_count)
    add_custom_command(TARGET instruction_count POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:instruction_count>"
            "${CMAKE_CURRENT_BINARY_DIR}/instruction_count")
    rocketnet_use_sodium(soak_sim)
    rocketnet_use_sodium(keygen)
    # The corpus replay transports: tests/fuzz/replay_main.cpp provides the main the
    # libFuzzer runtime would provide, reading each named file whole and
    # calling the harness's LLVMFuzzerTestOneInput once, so the committed
    # corpora replay on platforms with no libFuzzer runtime. Built against
    # the development library with the same includes as the NDEBUG fuzz
    # build in ci.yml.
    #
    # The pair harnesses (tests/fuzz/rocketnet_fuzz_pair.h: the server and client
    # transports' real receive loops and the scripted session over the
    # loopback transport) compile sdk/rocketnet_server_transport.cpp and
    # sdk/rocketnet_driver_loopback.cpp into the harness, as the unit suite's
    # loopback case does, so the harness object goes first on the link line:
    # lld-link loads an archive member as soon as an earlier object
    # references one of its symbols (see ROCKETNET_UNIT_TRANSPORT_SOURCE).
    set(ROCKETNET_FUZZ_PAIR_HARNESSES rocketnet_fuzz_server_transport rocketnet_fuzz_client_transport rocketnet_fuzz_session rocketnet_fuzz_session_raw)
    foreach(harness rocketnet_fuzz rocketnet_fuzz_message rocketnet_fuzz_connect_token rocketnet_fuzz_receive_structured rocketnet_fuzz_token_private rocketnet_fuzz_round_trip rocketnet_fuzz_config rocketnet_fuzz_xdp_frame rocketnet_fuzz_uring_recvmsg rocketnet_fuzz_gateway_netlink rocketnet_fuzz_payloads rocketnet_fuzz_hostile_client rocketnet_fuzz_endpoint rocketnet_fuzz_xdp_filter ${ROCKETNET_FUZZ_PAIR_HARNESSES})
        if(harness IN_LIST ROCKETNET_FUZZ_PAIR_HARNESSES)
            add_executable(fuzz_replay_${harness} tests/fuzz/${harness}.cpp tests/fuzz/replay_main.cpp)
        else()
            add_executable(fuzz_replay_${harness} tests/fuzz/replay_main.cpp tests/fuzz/${harness}.cpp)
        endif()
        target_compile_definitions(fuzz_replay_${harness} PRIVATE ROCKETNET_DEV=1)
        target_compile_features(fuzz_replay_${harness} PRIVATE cxx_std_17)
        target_include_directories(fuzz_replay_${harness} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/sdk"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        rocketnet_use_sodium(fuzz_replay_${harness})
        target_link_libraries(fuzz_replay_${harness} PRIVATE rocketnet_dev Threads::Threads)
    endforeach()
    # The XDP filter harness runs the filter where its host-C target exists
    # (GCC or Clang, not Windows); elsewhere it compiles to a no-op whose seed
    # generator writes without replaying.
    if(TARGET rocketnet_xdp_filter_host)
        target_link_libraries(fuzz_replay_rocketnet_fuzz_xdp_filter PRIVATE rocketnet_xdp_filter_host)
        target_compile_definitions(fuzz_replay_rocketnet_fuzz_xdp_filter PRIVATE ROCKETNET_FUZZ_XDP_FILTER_HOST=1)
    endif()
endif()

set(rocketnet_install_targets rocketnet)
if(TARGET rocketnet_shared)
    list(APPEND rocketnet_install_targets rocketnet_shared)
endif()
# Internal harnesses use repository-relative tests/helper includes.
foreach(harness client server soak load load_split harden_load soak_sim test_load_census)
    if(TARGET ${harness})
        target_include_directories(${harness} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
endforeach()

install(TARGETS ${rocketnet_install_targets} EXPORT RocketNetTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# rocketnet.h is the whole public C API.
install(FILES sdk/rocketnet.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/rocketnet)
install(FILES MBSL.md DESTINATION ${CMAKE_INSTALL_DATADIR}/rocketnet)
install(FILES sodium/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/rocketnet/sodium)
set(ROCKETNET_PACKAGE_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/RocketNet")
if(TARGET RocketNet::Uring)
    set(ROCKETNET_IO_URING_BUILT ON)
else()
    set(ROCKETNET_IO_URING_BUILT OFF)
endif()
configure_package_config_file(cmake/RocketNetConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/RocketNetConfig.cmake"
    INSTALL_DESTINATION ${ROCKETNET_PACKAGE_DIR})
# find_package compares numbers, so the package version is 1.9.0; the label
# v1.9.0 rides beside it as RocketNet_VERSION_STRING; the prerelease string
# is empty for this release (cmake/RocketNetConfig.cmake.in).
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/RocketNetConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(EXPORT RocketNetTargets NAMESPACE RocketNet:: DESTINATION ${ROCKETNET_PACKAGE_DIR})
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/RocketNetConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/RocketNetConfigVersion.cmake"
    cmake/RocketNetDependencies.cmake DESTINATION ${ROCKETNET_PACKAGE_DIR})

# The floating-point floor gate. Every target this tree compiles (the
# libraries, tests, examples and tools, in this directory and below) must carry
# its compiler family's floor: -ffp-contract=off for GCC, Clang and AppleClang;
# /fp:precise for MSVC; /fp:precise and -Xclang -ffp-contract=off for clang-cl.
# The family is read from the compiler ID and its command-line variant, and the
# floor is spelled here apart from ROCKETNET_FP_FLOOR, so a floor that drops a
# family's flag, or a target that replaces its options, fails the configure.
# A contracting flag (-ffp-contract=on or fast, -ffast-math, /fp:fast,
# /fp:contract) on any target fails it too.
function(rocketnet_collect_targets dir out)
    get_property(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(subdir IN LISTS subdirs)
        rocketnet_collect_targets("${subdir}" subdir_targets)
        list(APPEND targets ${subdir_targets})
    endforeach()
    set(${out} ${targets} PARENT_SCOPE)
endfunction()

function(rocketnet_check_fp_floor)
    if(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
        set(family "clang-cl")
        set(required "/fp:precise" "SHELL:-Xclang -ffp-contract=off")
    elseif(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        set(family "MSVC")
        set(required "/fp:precise")
    elseif(CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        set(family "${CMAKE_C_COMPILER_ID}")
        set(required "-ffp-contract=off")
    else()
        message(FATAL_ERROR "No floating-point floor is defined for C compiler ${CMAKE_C_COMPILER_ID}; add its family to rocketnet_check_fp_floor")
    endif()
    rocketnet_collect_targets("${CMAKE_CURRENT_SOURCE_DIR}" targets)
    set(checked 0)
    set(failures "")
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        if(NOT type MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY|EXECUTABLE)$")
            continue()
        endif()
        get_target_property(options ${target} COMPILE_OPTIONS)
        if(NOT options)
            set(options "")
        endif()
        foreach(flag IN LISTS required)
            if(NOT flag IN_LIST options)
                list(APPEND failures "${target} lacks ${flag}")
            endif()
        endforeach()
        foreach(option IN LISTS options)
            if(option MATCHES "-ffp-contract=(on|fast)|-ffast-math|^[/-]fp:(fast|contract)$")
                list(APPEND failures "${target} carries the contracting flag ${option}")
            endif()
        endforeach()
        math(EXPR checked "${checked} + 1")
    endforeach()
    if(failures)
        foreach(failure IN LISTS failures)
            message(SEND_ERROR "floating-point floor (${family}): ${failure}")
        endforeach()
        message(FATAL_ERROR "The ${family} floating-point floor does not hold on the targets above (docs/BUILD-REFERENCE.md, \"Floating point\")")
    endif()
    message(STATUS "Floating-point floor (${family}) on all ${checked} compiled targets")
endfunction()
rocketnet_check_fp_floor()

# The source audit's public-API cast check (source_audit_client_counter_access.cpp)
# reads every C/C++ source the build compiles into a program: every executable
# but the white-box suites, which test the internals on purpose (the unit and
# functional suites, the test_* programs, the source audit, the deterministic
# simulation and the fuzz replays). No list of directories: a new tool,
# example or benchmark is read the day it is added (VERIFY-3 W16). Read at the
# end, once every target is defined.
if(TARGET source_audit)
    get_property( ROCKETNET_AUDIT_TARGETS DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" PROPERTY BUILDSYSTEM_TARGETS )
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/CMakeLists.txt" AND ROCKETNET_BUILD_EXAMPLES)
        get_property( ROCKETNET_AUDIT_EXAMPLE_TARGETS DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/examples" PROPERTY BUILDSYSTEM_TARGETS )
        list( APPEND ROCKETNET_AUDIT_TARGETS ${ROCKETNET_AUDIT_EXAMPLE_TARGETS} )
    endif()
    set( ROCKETNET_PUBLIC_PROGRAM_SOURCES "" )
    foreach( audit_target IN LISTS ROCKETNET_AUDIT_TARGETS )
        get_target_property( audit_type ${audit_target} TYPE )
        if(NOT audit_type STREQUAL "EXECUTABLE" OR audit_target MATCHES "^(test|test_.*|functional|source_audit|dst|fuzz_.*)$")
            continue()
        endif()
        get_target_property( audit_dir ${audit_target} SOURCE_DIR )
        get_target_property( audit_sources ${audit_target} SOURCES )
        foreach( audit_source IN LISTS audit_sources )
            if(NOT audit_source MATCHES "\\.(c|cpp)$")
                continue()
            endif()
            get_filename_component( audit_path "${audit_source}" ABSOLUTE BASE_DIR "${audit_dir}" )
            file( RELATIVE_PATH audit_relative "${CMAKE_CURRENT_SOURCE_DIR}" "${audit_path}" )
            if(NOT audit_relative MATCHES "^(sdk/|\\.\\./)")
                list( APPEND ROCKETNET_PUBLIC_PROGRAM_SOURCES "${audit_relative}" )
            endif()
        endforeach()
    endforeach()
    list( REMOVE_DUPLICATES ROCKETNET_PUBLIC_PROGRAM_SOURCES )
    list( SORT ROCKETNET_PUBLIC_PROGRAM_SOURCES )
    string( REPLACE ";" "|" ROCKETNET_PUBLIC_PROGRAM_SOURCES_LIST "${ROCKETNET_PUBLIC_PROGRAM_SOURCES}" )
    set_property( SOURCE tests/source_audit_client_counter_access.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "ROCKETNET_PUBLIC_PROGRAM_SOURCES=\"${ROCKETNET_PUBLIC_PROGRAM_SOURCES_LIST}\"" )
endif()
