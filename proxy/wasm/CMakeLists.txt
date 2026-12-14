cmake_minimum_required(VERSION 3.22)
project(rocketnet_wasm LANGUAGES C CXX)

if (NOT EMSCRIPTEN)
    message(FATAL_ERROR "Configure RocketNet's WebAssembly build with emcmake")
endif()

cmake_path(SET rocketnet_root NORMALIZE "${CMAKE_CURRENT_SOURCE_DIR}/../..")
option(ROCKETNET_FIXED_POINT "Use Q32.32 seconds" OFF)
option(ROCKETNET_DEV "Enable development tokens and the echo demo" ON)
set(adapter_dir "${rocketnet_root}/proxy/adapter")
include("${rocketnet_root}/cmake/RocketnetSources.cmake")
list(TRANSFORM ROCKETNET_SDK_SOURCES PREPEND "${rocketnet_root}/")

add_library(rocketnet_wasm_sodium STATIC "${rocketnet_root}/sodium/sodium.c")
target_include_directories(rocketnet_wasm_sodium PUBLIC "${rocketnet_root}/sodium")
target_compile_options(rocketnet_wasm_sodium PRIVATE -sMEMORY64=2)

add_library(rocketnet_wasm STATIC ${ROCKETNET_SDK_SOURCES} "${adapter_dir}/browser_transport.cpp" WasmPlatform.cpp)
target_compile_features(rocketnet_wasm PUBLIC cxx_std_17)
target_include_directories(rocketnet_wasm PUBLIC "${rocketnet_root}/sdk" "${adapter_dir}")
# SDK config and packet lease layouts require a 64-bit C++ ABI. Emscripten
# lowers the memory accesses to ordinary Wasm32 before writing the module.
target_compile_options(rocketnet_wasm PUBLIC -sMEMORY64=2 PRIVATE
    -include "${CMAKE_CURRENT_SOURCE_DIR}/WasmPlatform.h"
    -ffp-contract=off)
target_compile_definitions(rocketnet_wasm
    PUBLIC ROCKETNET_DEV=$<BOOL:${ROCKETNET_DEV}> ROCKETNET_FIXED_POINT=$<BOOL:${ROCKETNET_FIXED_POINT}>
    PRIVATE ROCKETNET_XDP=0 ROCKETNET_IO_URING=0 ROCKETNET_TRANSPORT_REGISTRY_HEADER="browser_transport.inc")
target_link_options(rocketnet_wasm INTERFACE -sMEMORY64=2)
target_link_libraries(rocketnet_wasm PRIVATE rocketnet_wasm_sodium)

option(ROCKETNET_BUILD_BROWSER_ECHO "Build the echo module" ${ROCKETNET_DEV})
if(ROCKETNET_BUILD_BROWSER_ECHO)
add_executable(rocketnet_echo BrowserEcho.cpp)
set_target_properties(rocketnet_echo PROPERTIES OUTPUT_NAME rocketnet SUFFIX ".mjs")
target_link_libraries(rocketnet_echo PRIVATE rocketnet_wasm rocketnet_wasm_sodium)
target_link_options(rocketnet_echo PRIVATE --no-entry -sMODULARIZE=1 -sEXPORT_ES6=1
    -sENVIRONMENT=web,node -sEXPORTED_RUNTIME_METHODS=HEAPU8 -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=8388608)
endif()
