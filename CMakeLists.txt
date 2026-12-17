cmake_minimum_required(VERSION 3.20)
project(flint LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- Dependencies ---
find_package(Threads REQUIRED)
find_library(URING_LIB uring REQUIRED)
find_library(AIO_LIB aio REQUIRED)
find_library(UUID_LIB uuid REQUIRED)
find_library(TBB_LIB tbb) # optional depending on FASTER headers

# --- Flint Engine Library (C++20) ---
add_library(flint STATIC
  src/BufferPool.cpp
  src/LogBuffer.cpp
  src/StorageEngine.cpp
  src/backend.cpp
)
target_compile_features(flint PUBLIC cxx_std_20)
target_compile_options(flint PUBLIC -O3 -msse4.2)
target_compile_definitions(flint PUBLIC XXH_INLINE_ALL)
target_include_directories(flint PUBLIC
  "${CMAKE_SOURCE_DIR}/src"
  "${CMAKE_SOURCE_DIR}/src/third_party"
  "${CMAKE_SOURCE_DIR}/src/third_party/xxhash"
)
target_link_libraries(flint PUBLIC ${URING_LIB} Threads::Threads)

# --- FASTER Core Sources (Linux only, submodule stays clean) ---
set(FASTER_DIR "${CMAKE_SOURCE_DIR}/src/third_party/FASTER")
file(GLOB_RECURSE FASTER_SRCS CONFIGURE_DEPENDS "${FASTER_DIR}/cc/src/*.cc")
list(FILTER FASTER_SRCS EXCLUDE REGEX "windows|win32|azure|pmem|mock|test")

add_library(faster_core STATIC ${FASTER_SRCS})
target_compile_features(faster_core PUBLIC cxx_std_17)
target_compile_options(faster_core PUBLIC -O3)
target_include_directories(faster_core PUBLIC "${FASTER_DIR}/cc/src")
target_link_libraries(faster_core PUBLIC ${AIO_LIB} ${UUID_LIB} Threads::Threads)
if(TBB_LIB)
  target_link_libraries(faster_core PUBLIC ${TBB_LIB})
endif()

# --- Patch a Build-Time Copy of FASTER's Benchmark Harness ---
set(PATCH_FILE "${CMAKE_SOURCE_DIR}/bench/engine-hook.patch")
set(PATCHED_ROOT "${CMAKE_BINARY_DIR}/bench/faster_patched")
set(PATCHED_BENCH_DIR "${PATCHED_ROOT}/cc/benchmark-dir")
file(RELATIVE_PATH PATCHED_REL "${CMAKE_SOURCE_DIR}" "${PATCHED_ROOT}")

add_custom_command(
  OUTPUT
    "${PATCHED_BENCH_DIR}/benchmark.cc"
    "${PATCHED_BENCH_DIR}/benchmark.h"
  COMMAND ${CMAKE_COMMAND} -E rm -rf "${PATCHED_ROOT}"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${PATCHED_ROOT}/cc"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${FASTER_DIR}/cc/benchmark-dir" "${PATCHED_BENCH_DIR}"
  COMMAND git apply --unsafe-paths --directory=${PATCHED_REL} bench/engine-hook.patch
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  DEPENDS
    "${FASTER_DIR}/cc/benchmark-dir/benchmark.cc"
    "${FASTER_DIR}/cc/benchmark-dir/benchmark.h"
    "${PATCH_FILE}"
  COMMENT "Applying bench/engine-hook.patch to build-time copy of FASTER benchmark"
)

add_custom_target(faster_bench_patched DEPENDS
  "${PATCHED_BENCH_DIR}/benchmark.cc"
  "${PATCHED_BENCH_DIR}/benchmark.h"
)

# --- Baseline Binary: ycsb_faster ---
add_executable(ycsb_faster "${PATCHED_BENCH_DIR}/benchmark.cc")
set_target_properties(ycsb_faster PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bench"
)
target_include_directories(ycsb_faster PRIVATE "${PATCHED_BENCH_DIR}")
target_link_libraries(ycsb_faster PRIVATE faster_core)
add_dependencies(ycsb_faster faster_bench_patched)

# --- Engine Binary: ycsb_engine ---
add_executable(ycsb_engine "${PATCHED_BENCH_DIR}/benchmark.cc")
set_target_properties(ycsb_engine PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bench"
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
)
target_compile_definitions(ycsb_engine PRIVATE USE_MY_ENGINE)
target_include_directories(ycsb_engine PRIVATE
  "${PATCHED_BENCH_DIR}"
  "${CMAKE_SOURCE_DIR}/bench"
)
target_link_libraries(ycsb_engine PRIVATE flint faster_core)
add_dependencies(ycsb_engine faster_bench_patched)
