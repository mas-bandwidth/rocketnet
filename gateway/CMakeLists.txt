# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# The gateway's core: Linux with liburing 2.3 or later. Nothing here is built unless you ask for it:
#
#   bash gateway/deps/build.sh <directory>
#   cmake -S . -B build -DROCKETNET_BUILD_GATEWAY=ON -DGATEWAY_DEPS=<directory>      with RocketNet, or
#   cmake -S gateway -B build -DGATEWAY_DEPS=<directory>                             alone
#
# Without GATEWAY_DEPS only the parts that need no QUIC are built, with their tests.

cmake_minimum_required(VERSION 3.22)
project(rocketnet_gateway C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "the gateway's core needs Linux with io_uring. Elsewhere the door serves WebSockets without it (gateway/README.md)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)
find_library(GATEWAY_URING_LIBRARY NAMES uring REQUIRED)
find_path(GATEWAY_URING_INCLUDE_DIR NAMES liburing.h REQUIRED)

set(GATEWAY_DEPS "" CACHE PATH "what gateway/deps/build.sh made")
set(GATEWAY_BUILD_COMMIT "" CACHE STRING "the commit rocketnet_gateway_core --version says")
option(GATEWAY_FUZZ "build the fuzz target for libFuzzer in place of its replay (gateway/test/fuzz.sh)" OFF)

set(core ${CMAKE_CURRENT_SOURCE_DIR}/core)
set(test ${CMAKE_CURRENT_SOURCE_DIR}/test)
set(tlsf ${CMAKE_CURRENT_SOURCE_DIR}/deps/tlsf)
set(strict -Wall -Wextra -Wshadow -Wconversion -Wsign-conversion -Wundef -Werror)

add_library(gateway_core STATIC ${core}/packet_io.cpp ${core}/admission.cpp ${core}/gateway_core.cpp)
target_include_directories(gateway_core PUBLIC ${core} ${GATEWAY_URING_INCLUDE_DIR})
target_link_libraries(gateway_core PUBLIC ${GATEWAY_URING_LIBRARY} Threads::Threads)
target_compile_options(gateway_core PRIVATE ${strict})

set(gateway_programs "")
function(gateway_program name libraries)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE ${libraries})
    target_include_directories(${name} PRIVATE ${test})
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wshadow -Werror)
    set(gateway_programs ${gateway_programs} ${name} PARENT_SCOPE)
endfunction()

# No socket and no clock: packet_io_test, admission_test, gateway_core_test. This machine's kernel, over the loopback:
# packet_io_socket_test, packet_io_burst_test. By hand: packet_io_load, gateway_load. The trace_*.sh build the walks.

foreach(program packet_io_test admission_test gateway_core_test packet_io_socket_test packet_io_burst_test packet_io_load gateway_load)
    gateway_program(${program} gateway_core ${test}/${program}.cpp)
endforeach()

if(GATEWAY_DEPS)
    # to the address sanitizer a connection's memory is one block, so the fuzz build has an allocator it sees into

    set(tlsf_source ${tlsf}/tlsf.c)
    if(GATEWAY_FUZZ)
        set(tlsf_source ${test}/fuzz_tlsf.cpp)
    endif()
    add_library(gateway_quic STATIC ${core}/quic_server.cpp ${core}/quic_library.cpp ${core}/web_transport.cpp ${tlsf_source})
    target_include_directories(gateway_quic SYSTEM PUBLIC ${GATEWAY_DEPS}/include PRIVATE ${tlsf})
    target_link_libraries(gateway_quic PUBLIC gateway_core)
    foreach(library ngtcp2_crypto_boringssl ngtcp2 nghttp3 ssl crypto)
        target_link_libraries(gateway_quic PUBLIC ${GATEWAY_DEPS}/lib/lib${library}.a)
    endforeach()
    target_compile_options(gateway_quic PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${strict}>)

    # The lab program is for load tests, whose players share an address: it has no limits by address. Never ship it.

    gateway_program(rocketnet_gateway_core gateway_quic ${core}/main.cpp)
    gateway_program(rocketnet_gateway_core_lab gateway_quic ${core}/main.cpp)
    target_compile_definitions(rocketnet_gateway_core PRIVATE GATEWAY_BUILD_COMMIT="${GATEWAY_BUILD_COMMIT}")
    target_compile_definitions(rocketnet_gateway_core_lab PRIVATE GATEWAY_LAB)

    # No socket and no clock: quic_server_test, quic_library_test. By hand: quic_load, quic_return

    foreach(program quic_server_test quic_library_test quic_load quic_return)
        gateway_program(${program} gateway_quic ${test}/${program}.cpp)
    endforeach()
    target_link_options(quic_server_test PRIVATE -Wl,--wrap=malloc)

    # A hostile client, on the kept inputs (quic_fuzz_test, no socket and no clock) or on new ones (quic_fuzz)

    set(fuzz_program quic_fuzz_test)
    if(GATEWAY_FUZZ)
        set(fuzz_program quic_fuzz)
    endif()
    gateway_program(${fuzz_program} gateway_quic ${test}/fuzz_quic.cpp ${test}/fuzz_seal.c)
    target_include_directories(${fuzz_program} SYSTEM PRIVATE ${GATEWAY_DEPS}/src/ngtcp2/lib)
    target_compile_definitions(${fuzz_program} PRIVATE GATEWAY_FUZZ_INPUTS="${test}/fuzz_quic")
    target_link_options(${fuzz_program} PRIVATE -Wl,--wrap=ngtcp2_crypto_set_local_transport_params)
    if(GATEWAY_FUZZ)
        target_compile_definitions(${fuzz_program} PRIVATE GATEWAY_FUZZ)
        target_link_options(${fuzz_program} PRIVATE -fsanitize=fuzzer -Wl,--wrap=RAND_bytes)
    endif()
endif()

set_target_properties(gateway_core ${gateway_programs} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
add_custom_target(gateway_all DEPENDS ${gateway_programs})
