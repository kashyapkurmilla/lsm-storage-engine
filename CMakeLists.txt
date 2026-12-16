cmake_minimum_required(VERSION 3.16)
project(lsm VERSION 0.1.0 LANGUAGES CXX)

# ---- Language level -------------------------------------------------------
# C++20 gives us <bit> (std::endian, std::rotl), designated initialisers,
# and concepts. No C++23-only features are used, so clang-16/gcc-11 suffice.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Always emit compile_commands.json so clangd / clang-tidy work out of the box.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# ---- Options --------------------------------------------------------------
option(LSM_BUILD_TESTS  "Build unit tests"            ON)
option(LSM_BUILD_TOOLS  "Build command-line tools"    ON)
option(LSM_ASAN         "Address+UB sanitizer"        OFF)
option(LSM_TSAN         "Thread sanitizer"            OFF)

# ---- Warnings -------------------------------------------------------------
# -Werror in CI only; locally a warning should not stop you mid-thought.
add_library(lsm_flags INTERFACE)
target_compile_options(lsm_flags INTERFACE
  -Wall -Wextra -Wpedantic
  -Wshadow                 # a shadowed variable in a loop is a real bug source
  -Wnon-virtual-dtor
  -Wcast-align             # catches unaligned reinterpret_casts on ARM
  -Wunused
  -Woverloaded-virtual
  -Wdouble-promotion
  -Wformat=2
)

if(LSM_ASAN AND LSM_TSAN)
  message(FATAL_ERROR "ASan and TSan cannot be enabled together")
endif()

if(LSM_ASAN)
  target_compile_options(lsm_flags INTERFACE
    -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  target_link_options(lsm_flags INTERFACE -fsanitize=address,undefined)
endif()

if(LSM_TSAN)
  target_compile_options(lsm_flags INTERFACE
    -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(lsm_flags INTERFACE -fsanitize=thread)
endif()

# ---- The library ----------------------------------------------------------
add_library(lsm
  src/util/arena.cpp
  src/util/bloom.cpp
  src/util/coding.cpp
  src/util/hash.cpp
  src/util/crc32c.cpp
  src/util/env_posix.cpp
  src/util/status.cpp
  src/db/dbformat.cpp
  src/db/log_writer.cpp
  src/db/log_reader.cpp
  src/db/write_batch.cpp
  src/db/memtable.cpp
  src/db/db_iter.cpp
  src/db/db_impl.cpp
)
target_include_directories(lsm
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(lsm PUBLIC lsm_flags)
find_package(Threads REQUIRED)
target_link_libraries(lsm PUBLIC Threads::Threads)

# crc32c.cpp dispatches on CPU features at run time, so the *file* is compiled
# with SSE4.2 enabled while the rest of the library stays portable. Without
# that flag, _mm_crc32_u64 is unavailable even behind a runtime check.
#
# We compile-test the ACTUAL code we need rather than just probing whether the
# compiler accepts -msse4.2. Clang on arm64 (Apple Silicon) accepts unknown
# -m flags with only a warning, so a flag probe reports success and then
# <nmmintrin.h> and __builtin_cpu_supports fail to compile -- a confusing
# error on exactly the machines where SSE is irrelevant. Compiling the
# intrinsic and the feature query together is the check that actually answers
# the question "can this toolchain build the hardware path?"
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-msse4.2")
check_cxx_source_compiles("
  #include <nmmintrin.h>
  #include <cstdint>
  int main() {
    if (!__builtin_cpu_supports(\"sse4.2\")) return 1;
    uint64_t c = _mm_crc32_u64(0, 0);
    return static_cast<int>(c);
  }
" LSM_HAVE_SSE42_INTRINSIC)
unset(CMAKE_REQUIRED_FLAGS)

if(LSM_HAVE_SSE42_INTRINSIC)
  set_source_files_properties(src/util/crc32c.cpp
    PROPERTIES COMPILE_OPTIONS "-msse4.2")
  target_compile_definitions(lsm PRIVATE LSM_HAVE_SSE42=1)
  message(STATUS "crc32c: SSE4.2 hardware path available (runtime-dispatched)")
else()
  message(STATUS "crc32c: portable slicing-by-8 table path "
                 "(no SSE4.2 on this target -- expected on arm64)")
endif()

# ---- Tests ----------------------------------------------------------------
if(LSM_BUILD_TESTS)
  enable_testing()
  set(LSM_TESTS test_coding test_crc32c test_log test_recovery
                test_dbformat test_skiplist test_bloom)
  foreach(t ${LSM_TESTS})
    add_executable(${t} tests/${t}.cpp)
    target_link_libraries(${t} PRIVATE lsm)
    target_include_directories(${t} PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    add_test(NAME ${t} COMMAND ${t})
  endforeach()
endif()

# ---- Tools ----------------------------------------------------------------
if(LSM_BUILD_TOOLS)
  add_executable(lsm_hexdump tools/lsm_hexdump.cpp)
  target_link_libraries(lsm_hexdump PRIVATE lsm)
  target_include_directories(lsm_hexdump PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

  add_executable(crash_writer tools/crash_writer.cpp)
  target_link_libraries(crash_writer PRIVATE lsm)
  target_include_directories(crash_writer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

  add_executable(crash_verify tools/crash_verify.cpp)
  target_link_libraries(crash_verify PRIVATE lsm)
  target_include_directories(crash_verify PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

  add_executable(lsm_scan tools/lsm_scan.cpp)
  target_link_libraries(lsm_scan PRIVATE lsm)

  add_executable(bench_memtable tools/bench_memtable.cpp)
  target_link_libraries(bench_memtable PRIVATE lsm)
  target_include_directories(bench_memtable PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

  add_executable(quick_bench tools/quick_bench.cpp)
  target_link_libraries(quick_bench PRIVATE lsm)
  target_include_directories(quick_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

  # The worked example from docs/02-exercises.md. Uses ONLY the public
  # headers in include/ -- no src/ include path -- which is the proof that
  # the public API is self-contained.
  add_executable(demo examples/demo.cpp)
  target_link_libraries(demo PRIVATE lsm)
endif()
