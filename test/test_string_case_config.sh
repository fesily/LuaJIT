#!/usr/bin/env bash
# Exercise the CMake test registration on a JIT-capable host.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat > "$tmp/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(string_case_config C ASM)
enable_testing()
# The IR test must follow definitions inherited from an embedding project.
add_compile_definitions(LJ_OPT_STRING_CASE=0 LJ_OPT_VARG_MULTRES=0)
add_subdirectory("${LUAJIT_SOURCE}" luajit)
foreach(feature IN ITEMS string_case varg_multres)
  get_property(tests DIRECTORY "${LUAJIT_SOURCE}" PROPERTY TESTS)
  list(FILTER tests INCLUDE REGEX "_${feature}")
  list(LENGTH tests count)
  if(NOT count EQUAL EXPECTED_TESTS)
    message(FATAL_ERROR "Expected ${EXPECTED_TESTS} ${feature} tests, got: ${tests}")
  endif()
endforeach()
CMAKE

# Reuse one build directory to catch stale feature checks in both directions.
check() {
  cmake -S "$tmp" -B "$tmp/build" -DLUAJIT_SOURCE="$root" \
    -DEXPECTED_TESTS="$1" -DLUAJIT_DISABLE_JIT="$2" -DCMAKE_C_FLAGS="$3"
  cmake --build "$tmp/build" --target luajit luajit-arenagc
  ctest --test-dir "$tmp/build" -R '_(string_case|varg_multres)' --output-on-failure
}

check 6 OFF ""
check 2 ON  ""
check 4 OFF "-DLUAJIT_DISABLE_JITUTIL"
check 6 OFF ""
