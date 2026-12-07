# can-adjust host build: portable firmware core + simulator + tests, compiled
# natively for macOS/Linux. Same sources as the ESP-IDF build.
#
#   cmake -S host -B build-host -G Ninja && cmake --build build-host && ctest --test-dir build-host
cmake_minimum_required(VERSION 3.16)
if(APPLE)
  # GNU binutils (e.g. Homebrew) produce archives ld64 cannot read
  set(CMAKE_AR /usr/bin/ar CACHE FILEPATH "" FORCE)
  set(CMAKE_RANLIB /usr/bin/ranlib CACHE FILEPATH "" FORCE)
endif()
project(can_adjust_host C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(FW_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)
add_compile_definitions(_GNU_SOURCE) # strcasestr, memmem on glibc

option(CA_SANITIZE "Build with ASan + UBSan" ON)
option(CA_FUZZ "Build libFuzzer targets (clang only)" OFF)

if(CA_SANITIZE AND NOT CA_FUZZ)
  # ASan's runtime deadlocks at start-up on recent macOS (dyld + malloc zone);
  # macOS runs UBSan only, Linux CI runs ASan + UBSan.
  if(APPLE)
    set(CA_SAN "undefined")
  else()
    set(CA_SAN "address,undefined")
  endif()
  add_compile_options(-fsanitize=${CA_SAN} -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${CA_SAN})
endif()

if(CA_FUZZ)
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

include(FetchContent)

# ---- third-party: prefer the copies inside ESP-IDF, fall back to downloads
set(IDF_DIR "$ENV{IDF_PATH}")
if(IDF_DIR AND EXISTS "${IDF_DIR}/components/mbedtls/mbedtls/CMakeLists.txt")
  set(MBEDTLS_SRC "${IDF_DIR}/components/mbedtls/mbedtls")
  set(UNITY_SRC "${IDF_DIR}/components/unity/unity/src")
else()
  FetchContent_Declare(mbedtls_dl DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.4/mbedtls-3.6.4.tar.bz2)
  FetchContent_Declare(unity_dl DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    URL https://github.com/ThrowTheSwitch/Unity/archive/refs/tags/v2.6.1.tar.gz)
  FetchContent_Populate(mbedtls_dl)
  FetchContent_Populate(unity_dl)
  set(MBEDTLS_SRC "${mbedtls_dl_SOURCE_DIR}")
  set(UNITY_SRC "${unity_dl_SOURCE_DIR}/src")
endif()

set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(GEN_FILES OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
add_subdirectory(${MBEDTLS_SRC} ${CMAKE_BINARY_DIR}/mbedtls EXCLUDE_FROM_ALL)

add_library(unity STATIC ${UNITY_SRC}/unity.c)
target_include_directories(unity PUBLIC ${UNITY_SRC})
target_compile_definitions(unity PUBLIC UNITY_INCLUDE_DOUBLE UNITY_SUPPORT_64)

# ---- core library (identical sources to components/ca_core)
file(GLOB CA_CORE_SRCS CONFIGURE_DEPENDS ${FW_ROOT}/components/ca_core/src/*.c ${FW_ROOT}/components/ca_core/src/proto/*.c)
file(GLOB NANOPB_SRCS CONFIGURE_DEPENDS ${FW_ROOT}/components/nanopb/*.c)
add_library(ca_core STATIC ${CA_CORE_SRCS} ${NANOPB_SRCS} ${CMAKE_CURRENT_LIST_DIR}/platform_host.c)
target_include_directories(ca_core PUBLIC
  ${FW_ROOT}/components/ca_core/include
  ${FW_ROOT}/components/ca_core/src/proto
  ${FW_ROOT}/components/nanopb)
target_compile_definitions(ca_core PUBLIC CA_HOST=1 PB_FIELD_32BIT=1)
target_compile_options(ca_core PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
target_link_libraries(ca_core PUBLIC mbedcrypto)
find_package(Threads REQUIRED)
target_link_libraries(ca_core PUBLIC Threads::Threads)
if(NOT APPLE)
  target_link_libraries(ca_core PUBLIC m)
endif()

# ---- simulator executable the apps connect to (WebSocket on :8730)
add_library(ca_host STATIC host_platform.c ws_server.c)
target_include_directories(ca_host PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(ca_host PUBLIC ca_core)
add_executable(can-adjust-sim main_host.c)
target_link_libraries(can-adjust-sim ca_host)
if(APPLE)
  target_compile_definitions(can-adjust-sim PRIVATE CA_HAVE_DNSSD=1)
endif()

# ---- tests
enable_testing()
file(GLOB TEST_SRCS CONFIGURE_DEPENDS ${FW_ROOT}/test/host/test_*.c)
foreach(src ${TEST_SRCS})
  get_filename_component(name ${src} NAME_WE)
  add_executable(${name} ${src} ${FW_ROOT}/test/host/support.c)
  target_include_directories(${name} PRIVATE ${FW_ROOT}/test/host)
  target_link_libraries(${name} ca_host unity)
  target_compile_definitions(${name} PRIVATE CA_DEV_KEY="${FW_ROOT}/keys/dev_ota_private.pem" CA_FIXTURES="${FW_ROOT}/test/fixtures")
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endforeach()

# ---- fuzzers (clang -fsanitize=fuzzer)
if(CA_FUZZ)
  file(GLOB FUZZ_SRCS CONFIGURE_DEPENDS ${FW_ROOT}/test/fuzz/fuzz_*.c)
  foreach(src ${FUZZ_SRCS})
    get_filename_component(name ${src} NAME_WE)
    add_executable(${name} ${src})
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(${name} ca_host)
  endforeach()
endif()
