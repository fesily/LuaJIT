#!/usr/bin/env bash
# Check XLOAD test registration on an x86/x64 host with JIT and FFI.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat > "$tmp/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(xload_barrier_config C ASM)
enable_testing()
if(PARENT_DISABLE_FFI)
  add_compile_definitions(LUAJIT_DISABLE_FFI)
endif()
add_subdirectory("${LUAJIT_SOURCE}" luajit)
get_property(tests DIRECTORY "${LUAJIT_SOURCE}" PROPERTY TESTS)
list(FILTER tests INCLUDE REGEX "_xload_barrier(_jit_off)?$")
list(LENGTH tests count)
if(NOT count EQUAL EXPECTED_TESTS)
  message(FATAL_ERROR "Expected ${EXPECTED_TESTS} XLOAD tests, got ${count} (${tests})")
endif()
CMAKE

# Reuse the build directory to exercise both directions of the FFI probe.
check() {
  cmake -S "$tmp" -B "$tmp/build" -DLUAJIT_SOURCE="$root" \
    -DEXPECTED_TESTS="$1" -DPARENT_DISABLE_FFI="$2" -DCMAKE_C_FLAGS="$3"
}

check 4 OFF ""
check 0 ON  ""
check 4 OFF ""
check 0 OFF "-DLUAJIT_DISABLE_FFI"
check 4 OFF ""
