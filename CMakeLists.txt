# Added LUA_ADD_EXECUTABLE Ryan Phillips <ryan at trolocsis.com>
# This CMakeLists.txt has been first taken from LuaDist
# Copyright (C) 2007-2011 LuaDist.
# Created by Peter Drahoš
# Redistribution and use of this file is allowed according to the terms of the MIT license.
# Debugged and (now seriously) modified by Ronan Collobert, for Torch7

project(LuaJIT C ASM)
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

SET(LUAJIT_DIR ${CMAKE_CURRENT_SOURCE_DIR})

SET(CMAKE_REQUIRED_INCLUDES
  ${LUAJIT_DIR}
  ${LUAJIT_DIR}/src
  ${CMAKE_CURRENT_BINARY_DIR}
)

OPTION(WITH_AMALG "Build eveything in one shot (needs memory)" ON)
option(WITH_SHARED_LUA "build shared lua" ON)
option(LUAJIT_TEST_TAILCALL "Build native tail-call and hook tests." OFF)
option(LJ_DS_REGISTRY2 "Use the separate DS second registry (default: alias)" ON)
if(LJ_DS_REGISTRY2)
  ADD_DEFINITIONS(-DLJ_DS_REGISTRY2=1)
else()
  ADD_DEFINITIONS(-DLJ_DS_REGISTRY2=0)
endif()

# Ugly warnings
IF(MSVC)
  ADD_DEFINITIONS(-D_CRT_SECURE_NO_WARNINGS)
ENDIF()

# Various includes
INCLUDE(CheckLibraryExists)
INCLUDE(CheckFunctionExists)
INCLUDE(CheckCSourceCompiles)
INCLUDE(CheckTypeSize)

# LuaJIT specific
option(LUAJIT_DISABLE_FFI "Disable FFI." OFF)
option(LUAJIT_ENABLE_LUA52COMPAT "Enable Lua 5.2 compatibility." OFF)
option(LUAJIT_DISABLE_JIT "Disable JIT." OFF)
option(LUAJIT_ENABLE_ETW "Enable Windows ETW JIT symbols (Windows + JIT only)." OFF)
option(LUAJIT_CPU_SSE2 "Use SSE2 instead of x87 instructions." ON)
option(LUAJIT_CPU_NOCMOV "Disable NOCMOV." OFF)
option(LUAJIT_DISABLE_GC64 "Disable GC64" OFF)
option(LUA_COMPAT_TABLE_ITERATION "Enable Lua 5.1 table iteration on x64 GC64." ON)
option(LUA_COMPAT_DEADKEY "Mark deleted collectible keys during GC." OFF)
if(NOT LUA_COMPAT_TABLE_ITERATION)
  add_definitions(-DLUA_COMPAT_TABLE_ITERATION=0)
endif()
if(LUA_COMPAT_DEADKEY)
  add_definitions(-DLUA_COMPAT_DEADKEY=1)
endif()
option(LJ_OPT_JMPX "Enable interpreter-only long jumps on x64 GC64." OFF)
option(LJ_OPT_TABLE_SWEEP "Sweep tables on separate chains in classic GC only." OFF)
option(LUA_COMPAT_VARARG_N "Enable legacy Lua 5.1 arg.n population." OFF)
option(LUAJIT_ENABLE_FSANITIZE "Enable fsanitize" OFF)
option(LUAJIT_NUMMODE "num mode" 2)
MARK_AS_ADVANCED(LUAJIT_DISABLE_FFI LUAJIT_ENABLE_LUA52COMPAT
  LUAJIT_DISABLE_GC64
  LUAJIT_DISABLE_JIT LUAJIT_CPU_SSE2 LUAJIT_CPU_NOCMOV)

# By default lj_arch.h follows LJ_DS. Accept an explicit CMake override.
if(DEFINED LJ_OPT_TABLE_REMOVE)
  if(LJ_OPT_TABLE_REMOVE)
    set(_lj_remove 1)
  else()
    set(_lj_remove 0)
  endif()
  add_definitions(-DLJ_OPT_TABLE_REMOVE=${_lj_remove})
  list(APPEND CMAKE_REQUIRED_DEFINITIONS -DLJ_OPT_TABLE_REMOVE=${_lj_remove})
endif()

IF(LUAJIT_DISABLE_FFI)
  ADD_DEFINITIONS(-DLUAJIT_DISABLE_FFI)
ENDIF()

IF(LUAJIT_ENABLE_LUA52COMPAT)
  ADD_DEFINITIONS(-DLUAJIT_ENABLE_LUA52COMPAT)
ENDIF()

IF(LUAJIT_DISABLE_GC64)
  ADD_DEFINITIONS(-DLUAJIT_DISABLE_GC64)
  LIST(APPEND CMAKE_REQUIRED_DEFINITIONS -DLUAJIT_DISABLE_GC64)
ENDIF()

# Follow lj_arch.h unless the caller overrides the case optimization.
if(DEFINED LJ_OPT_STRING_CASE)
  if(LJ_OPT_STRING_CASE)
    set(_lj_case 1)
  else()
    set(_lj_case 0)
  endif()
  add_definitions(-DLJ_OPT_STRING_CASE=${_lj_case})
endif()

IF(LUAJIT_DISABLE_JIT)
  ADD_DEFINITIONS(-DLUAJIT_DISABLE_JIT)
  LIST(APPEND CMAKE_REQUIRED_DEFINITIONS -DLUAJIT_DISABLE_JIT)
ENDIF()

IF(LUAJIT_ENABLE_ETW)
  ADD_DEFINITIONS(-DLUAJIT_ENABLE_ETW)
ENDIF()

IF(LUAJIT_CPU_SSE2)
  ADD_DEFINITIONS(-DLUAJIT_CPU_SSE2)
ENDIF()

IF(LUAJIT_CPU_NOCMOV)
  ADD_DEFINITIONS(-DLUAJIT_CPU_NOCMOV)
ENDIF()

IF(LJ_OPT_JMPX)
  ADD_DEFINITIONS(-DLJ_OPT_JMPX=1)
ENDIF()
# Leave the architecture-dependent default in lj_arch.h unless overridden.
if(DEFINED LUA_COMPAT_ARG51)
  if(LUA_COMPAT_ARG51)
    set(_arg51 1)
  else()
    set(_arg51 0)
  endif()
  add_definitions(-DLUA_COMPAT_ARG51=${_arg51})
  list(APPEND CMAKE_REQUIRED_DEFINITIONS -DLUA_COMPAT_ARG51=${_arg51})
endif()

IF(LUA_COMPAT_VARARG_N)
  ADD_DEFINITIONS(-DLUA_COMPAT_VARARG_N=1)
  LIST(APPEND CMAKE_REQUIRED_DEFINITIONS -DLUA_COMPAT_VARARG_N=1)
ENDIF()

IF(LUAJIT_NUMMODE)
  add_definitions(-DLUAJIT_NUMMODE=${LUAJIT_NUMMODE})
ENDIF()

# Largest hash part colocated by LJ_OPT_HASH_COLO. Leave the default in
# lj_arch.h unless overridden with -DLJ_OPT_HASH_COLO_MAX=4, 8 or 16.
if(DEFINED LJ_OPT_HASH_COLO_MAX)
  if(NOT "${LJ_OPT_HASH_COLO_MAX}" MATCHES "^(4|8|16)$")
    message(FATAL_ERROR "LJ_OPT_HASH_COLO_MAX must be 4, 8 or 16")
  endif()
  add_definitions(-DLJ_OPT_HASH_COLO_MAX=${LJ_OPT_HASH_COLO_MAX})
  list(APPEND CMAKE_REQUIRED_DEFINITIONS -DLJ_OPT_HASH_COLO_MAX=${LJ_OPT_HASH_COLO_MAX})
endif()
######

if (LUAJIT_ENABLE_FSANITIZE)
      message(STATUS "luajit debug mode")
      # ASSERT/APICHECK + ASan instrumentation are global.
      # Do NOT define LUAJIT_USE_SYSMALLOC here: lj_arch.h disables LJ_HASGCARENA
      # (and thus LJ_HASGCMARK) under SYSMALLOC, while the arenagc variant still
      # passes -D LJ_HASGCMARK to DynASM. That mismatch makes buildvm fail with
      # undeclared LJ_GC_GRAY. Classic GC needs SYSMALLOC for ASan visibility of
      # dlmalloc; apply it only to the default variant below. Arena GC has its
      # own ASan poison helpers in lj_asan.h (same contract as Makefile ASAN=1).
      # ASan flags applied per shared library target (not host tools).
      # ASSERT/APICHECK stay on for correctness traps, but the O(live) fullgc
      # shadow-mark verify and per-step checkheap walks are too expensive for
      # ASAN game/CI runs — gate them off (re-enable pure -DLUA_USE_ASSERT
      # without these for deep GC diagnosis).
      add_definitions(-DLUA_USE_APICHECK -DLUA_USE_ASSERT)
      add_definitions(-DLJ_GC_NOSTEPVERIFY -DLJ_GC_NOFULLGCVERIFY)
endif()

CHECK_TYPE_SIZE("void*" SIZEOF_VOID_P)
IF(SIZEOF_VOID_P EQUAL 8)
  ADD_DEFINITIONS(-D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE)
ENDIF()

if ( WIN32 AND NOT CYGWIN )
  set ( LJVM_MODE peobj )
elseif ( APPLE )
  set ( LJVM_MODE machasm )
else ()
  set ( LJVM_MODE elfasm )
endif ()

IF(NOT WIN32)
  FIND_LIBRARY(DL_LIBRARY "dl")
  IF(DL_LIBRARY)
    SET(CMAKE_REQUIRED_LIBRARIES ${DL_LIBRARY})
    LIST(APPEND LIBS ${DL_LIBRARY})
  ENDIF(DL_LIBRARY)
  CHECK_FUNCTION_EXISTS(dlopen LUA_USE_DLOPEN)
  IF(NOT LUA_USE_DLOPEN)
    MESSAGE(FATAL_ERROR "Cannot compile a useful lua.
Function dlopen() seems not to be supported on your platform.
Apparently you are not on a Windows platform as well.
So lua has no way to deal with shared libraries!")
  ENDIF(NOT LUA_USE_DLOPEN)
ENDIF(NOT WIN32)

IF(WIN32 AND LUAJIT_ENABLE_ETW)
  # lj_etw.c uses the ETW provider API (EventRegister/EventWrite).
  LIST(APPEND LIBS advapi32)
ENDIF()

check_library_exists(m sin "" LUA_USE_LIBM)
if ( LUA_USE_LIBM )
  list ( APPEND LIBS m )
endif ()

if ( CMAKE_SYSTEM_NAME MATCHES "OpenBSD")
  list ( APPEND LIBS pthread c++abi )
endif ()

## SOURCES
MACRO(LJ_TEST_ARCH stuff)
  CHECK_C_SOURCE_COMPILES("
#undef ${stuff}
#include \"lj_arch.h\"
#if ${stuff}
int main() { return 0; }
#else
#error \"not defined\"
#endif
" ${stuff})
ENDMACRO()

MACRO(LJ_TEST_ARCH_VALUE stuff value)
  CHECK_C_SOURCE_COMPILES("
#undef ${stuff}
#include \"lj_arch.h\"
#if ${stuff} == ${value}
int main() { return 0; }
#else
#error \"not defined\"
#endif
" ${stuff}_${value})
ENDMACRO()


FOREACH(arch X64 X86 ARM ARM64 PPC PPCSPE MIPS)
  LJ_TEST_ARCH(LJ_TARGET_${arch})
  if(LJ_TARGET_${arch})
    STRING(TOLOWER ${arch} TARGET_LJARCH)
    MESSAGE(STATUS "LuaJIT Target: ${TARGET_LJARCH}")
    BREAK()
  ENDIF()
ENDFOREACH()

IF(NOT TARGET_LJARCH)
  MESSAGE(FATAL_ERROR "architecture not supported")
ELSE()
  MESSAGE(STATUS "LuaJIT target ${TARGET_LJARCH}")
ENDIF()

FILE(GLOB jit_files ${LUAJIT_DIR}/src/jit/*.lua)

SET(DASM_ARCH ${TARGET_LJARCH})
SET(DASM_FLAGS)
SET(DASM_EXTRAS)
SET(TARGET_ARCH)
LIST(APPEND TARGET_ARCH "LUAJIT_TARGET=LUAJIT_ARCH_${TARGET_LJARCH}")
LJ_TEST_ARCH_VALUE(LJ_LE 1)
IF(LJ_LE_1)
  SET(DASM_FLAGS ${DASM_FLAGS} -D ENDIAN_LE)
ELSE()
  SET(DASM_FLAGS ${DASM_FLAGS} -D ENDIAN_BE)
ENDIF()
LJ_TEST_ARCH_VALUE(LJ_ARCH_BITS 64)
IF(LJ_ARCH_BITS_64)
  SET(DASM_FLAGS ${DASM_FLAGS} -D P64)
ENDIF()

function(_luajit_dash_d defs_out)
  set(_out_defs "")
  foreach(_def IN LISTS ARGN)
    if(_def MATCHES "^[-/]D")
      list(APPEND _out_defs "${_def}")
    else()
      list(APPEND _out_defs "-D${_def}")
    endif()
  endforeach()
  set(${defs_out} "${_out_defs}" PARENT_SCOPE)
endfunction()

# Match the directory definitions used by buildvm and the VM, including
# overrides inherited from a parent project. Recheck on every configure.
function(luajit_check_jit_features)
  get_directory_property(_defs COMPILE_DEFINITIONS)
  _luajit_dash_d(CMAKE_REQUIRED_DEFINITIONS ${_defs} ${CMAKE_REQUIRED_DEFINITIONS})
  unset(LJ_HASJIT_1 CACHE)
  LJ_TEST_ARCH_VALUE(LJ_HASJIT 1)
  unset(LJ_HASFFI_1 CACHE)
  LJ_TEST_ARCH_VALUE(LJ_HASFFI 1)
  unset(LJ_HAS_JITUTIL CACHE)
  check_c_source_compiles([=[
#ifdef LUAJIT_DISABLE_JITUTIL
#error "disabled"
#endif
int main(void) { return 0; }
]=] LJ_HAS_JITUTIL)
  unset(LJ_OPT_STRING_CASE_ON CACHE)
  check_c_source_compiles([=[
#include "lj_arch.h"
#if !LJ_OPT_STRING_CASE
#error "disabled"
#endif
int main(void) { return 0; }
]=] LJ_OPT_STRING_CASE_ON)
endfunction()
luajit_check_jit_features()
IF(LJ_HASJIT_1)
  SET(DASM_FLAGS ${DASM_FLAGS} -D JIT)
ENDIF()
IF(LJ_HASFFI_1)
  SET(DASM_FLAGS ${DASM_FLAGS} -D FFI)
ENDIF()
LJ_TEST_ARCH_VALUE(LJ_DUALNUM 1)
IF(LJ_DUALNUM_1)
  SET(DASM_FLAGS ${DASM_FLAGS} -D DUALNUM)
ENDIF()
LJ_TEST_ARCH_VALUE(LJ_ARCH_HASFPU 1)
IF(LJ_ARCH_HASFPU_1)
  SET(DASM_FLAGS ${DASM_FLAGS} -D FPU)
  LIST(APPEND TARGET_ARCH "LJ_ARCH_HASFPU=1")
ELSE()
  LIST(APPEND TARGET_ARCH "LJ_ARCH_HASFPU=0")
ENDIF()
LJ_TEST_ARCH_VALUE(LJ_ABI_SOFTFP 1)
IF(NOT LJ_ABI_SOFTFP_1)
  SET(DASM_FLAGS ${DASM_FLAGS} -D HFABI)
  LIST(APPEND TARGET_ARCH "LJ_ABI_SOFTFP=0")
ELSE()
  LIST(APPEND TARGET_ARCH "LJ_ABI_SOFTFP=1")
ENDIF()
LJ_TEST_ARCH_VALUE(LJ_NO_UNWIND 1)
IF(LJ_NO_UNWIND_1)
  SET(DASM_FLAGS ${DASM_FLAGS} -D NO_UNWIND)
  LIST(APPEND TARGET_ARCH "LUAJIT_NO_UNWIND=1")
ENDIF()
# CHECK_C_SOURCE_COMPILES inherits CMAKE_C_FLAGS and CMAKE_REQUIRED_DEFINITIONS,
# but NOT directory ADD_DEFINITIONS / add_compile_definitions (such as
# -DLUAJIT_ENABLE_LUA52COMPAT). Carry directory COMPILE_DEFINITIONS into the
# feature probes below, matching luajit_probe_variant_dasm.
set(_lj_saved_req_defs "${CMAKE_REQUIRED_DEFINITIONS}")
get_directory_property(_lj_probe_dir_defs COMPILE_DEFINITIONS)
foreach(_def IN LISTS _lj_probe_dir_defs)
  if(_def MATCHES "^[-/]D")
    list(APPEND CMAKE_REQUIRED_DEFINITIONS "${_def}")
  else()
    list(APPEND CMAKE_REQUIRED_DEFINITIONS "-D${_def}")
  endif()
endforeach()
if(CMAKE_REQUIRED_DEFINITIONS)
  list(REMOVE_DUPLICATES CMAKE_REQUIRED_DEFINITIONS)
endif()
# Leave the default to lj_arch.h unless explicitly overridden by CMake.
if(DEFINED LJ_OPT_STRING_PATTERNS)
  if(LJ_OPT_STRING_PATTERNS)
    set(_lj_patterns 1)
  else()
    set(_lj_patterns 0)
  endif()
  add_definitions(-DLJ_OPT_STRING_PATTERNS=${_lj_patterns})
  list(APPEND CMAKE_REQUIRED_DEFINITIONS -DLJ_OPT_STRING_PATTERNS=${_lj_patterns})
endif()
unset(LJ_OPT_STRING_PATTERNS_ON CACHE)
check_c_source_compiles([=[
#include "lj_arch.h"
#if !LJ_OPT_STRING_PATTERNS
#error "disabled"
#endif
int main(void) { return 0; }
]=] LJ_OPT_STRING_PATTERNS_ON)
# The iteration fingerprints depend on both the table layout and string IDs.
# Probe lj_arch.h to honor compatibility defaults and parent project overrides.
unset(LJ_ITERATION_TESTS_ON CACHE)
check_c_source_compiles([=[
#include "lj_arch.h"
#if !(LUA_COMPAT_TABLE_ITERATION && LJ_DS_STR_HASH_PATCH)
#error "iteration fingerprints unavailable"
#endif
int main(void) { return 0; }
]=] LJ_ITERATION_TESTS_ON)
unset(LUA_COMPAT_DEADKEY_ON CACHE)
check_c_source_compiles([=[
#include "lj_arch.h"
#if !LUA_COMPAT_DEADKEY
#error "disabled"
#endif
int main(void) { return 0; }
]=] LUA_COMPAT_DEADKEY_ON)
# jit.util is compiled out by LUAJIT_DISABLE_JITUTIL; the IR test needs it.
unset(LJ_HAS_JITUTIL CACHE)
check_c_source_compiles([=[
#ifdef LUAJIT_DISABLE_JITUTIL
#error "disabled"
#endif
int main(void) { return 0; }
]=] LJ_HAS_JITUTIL)

unset(LUA_COMPAT_ARG51_ON CACHE)
check_c_source_compiles([=[
#include "lj_arch.h"
#if !LUA_COMPAT_ARG51
#error "disabled"
#endif
int main(void) { return 0; }
]=] LUA_COMPAT_ARG51_ON)
unset(LUA_COMPAT_VARARG_N_ON CACHE)
check_c_source_compiles([=[
#include "lj_arch.h"
#if !LUA_COMPAT_VARARG_N
#error "disabled"
#endif
int main(void) { return 0; }
]=] LUA_COMPAT_VARARG_N_ON)

# Lua 5.1 tail-call counts (vm_x64.dasc .if). No #undef here, unlike
# LJ_TEST_ARCH_VALUE: a -DLUA_COMPAT_TAILCALL_COUNT=0 override must count.
CHECK_C_SOURCE_COMPILES("
#include \"lj_arch.h\"
#if LUA_COMPAT_TAILCALL_COUNT
int main() { return 0; }
#else
#error \"not enabled\"
#endif
" LUA_COMPAT_TAILCALL_COUNT_ON)
IF(LUA_COMPAT_TAILCALL_COUNT_ON)
  SET(DASM_FLAGS ${DASM_FLAGS} -D LUA_COMPAT_TAILCALL_COUNT)
ENDIF()
unset(LJ_OPT_TABLE_REMOVE_ON CACHE)
CHECK_C_SOURCE_COMPILES("
#include \"lj_arch.h\"
#if LJ_OPT_TABLE_REMOVE
int main() { return 0; }
#else
#error \"not enabled\"
#endif
" LJ_OPT_TABLE_REMOVE_ON)
IF(LJ_OPT_TABLE_REMOVE_ON)
  SET(DASM_FLAGS ${DASM_FLAGS} -D LJ_OPT_TABLE_REMOVE)
ENDIF()
# A parent project or CMAKE_C_FLAGS can also select the collector and sweep mode.
unset(LJ_HASGCARENA_0 CACHE)
LJ_TEST_ARCH_VALUE(LJ_HASGCARENA 0)
unset(LJ_OPT_TABLE_SWEEP_ON CACHE)
if(LJ_OPT_TABLE_SWEEP)
  set(LJ_OPT_TABLE_SWEEP_ON ON)
else()
  check_c_source_compiles([=[
#include "lj_arch.h"
#if !LJ_OPT_TABLE_SWEEP
#error "disabled"
#endif
int main(void) { return 0; }
]=] LJ_OPT_TABLE_SWEEP_ON)
endif()
unset(LUA_COMPAT_STRFMT_ON CACHE)
check_c_source_compiles([=[
#include "lj_arch.h"
#if !(LUA_COMPAT_STRFMT)
#error "disabled"
#endif
int main(void) { return 0; }
]=] LUA_COMPAT_STRFMT_ON)
unset(LJ_OPT_JMPX_ON CACHE)
CHECK_C_SOURCE_COMPILES("
#include \"lj_arch.h\"
#if LJ_OPT_JMPX
int main() { return 0; }
#else
#error \"not enabled\"
#endif
" LJ_OPT_JMPX_ON)
IF(LJ_OPT_JMPX_ON)
  SET(DASM_FLAGS ${DASM_FLAGS} -D LJ_OPT_JMPX)
  set(_lj_jmpx_mode on)
ELSE()
  set(_lj_jmpx_mode off)
ENDIF()
unset(LUA_COMPAT_TAILCALL_CFRAME_ON CACHE)
CHECK_C_SOURCE_COMPILES("
#include \"lj_arch.h\"
#if LUA_COMPAT_TAILCALL_CFRAME
int main() { return 0; }
#else
#error \"not enabled\"
#endif
" LUA_COMPAT_TAILCALL_CFRAME_ON)
unset(LUA_COMPAT_MINMAX_ON CACHE)
CHECK_C_SOURCE_COMPILES("
#include \"lj_arch.h\"
#if LUA_COMPAT_MINMAX
int main() { return 0; }
#else
#error \"not enabled\"
#endif
" LUA_COMPAT_MINMAX_ON)
# math.mod registration and table.setn errors (PR #7). open_math.c only needs
# math.mod, which requires LJ_DS && LUA_COMPAT_MATH. stdlib51.lua also checks
# table.setn, which requires LUA_COMPAT_SETN, so it needs all three.
unset(LUA_COMPAT_OPEN_MATH_ON CACHE)
CHECK_C_SOURCE_COMPILES("
#include \"lj_arch.h\"
#if LJ_DS && LUA_COMPAT_MATH
int main() { return 0; }
#else
#error \"not enabled\"
#endif
" LUA_COMPAT_OPEN_MATH_ON)
unset(LUA_COMPAT_STDLIB51_ON CACHE)
CHECK_C_SOURCE_COMPILES("
#include \"lj_arch.h\"
#if LJ_DS && LUA_COMPAT_MATH && LUA_COMPAT_SETN
int main() { return 0; }
#else
#error \"not enabled\"
#endif
" LUA_COMPAT_STDLIB51_ON)
unset(LJ_DS_DEBUG_GETINFO_PATCH_ON CACHE)
check_c_source_compiles([=[
#include "lj_arch.h"
#if !LJ_DS_DEBUG_GETINFO_PATCH
#error "disabled"
#endif
int main(void) { return 0; }
]=] LJ_DS_DEBUG_GETINFO_PATCH_ON)
set(CMAKE_REQUIRED_DEFINITIONS "${_lj_saved_req_defs}")
IF(WIN32)
  SET(DASM_FLAGS ${DASM_FLAGS} -LN -D WIN)
  SET(DASM_EXTRAS ${DASM_EXTRAS} -LN -D WIN)
ENDIF()
IF(TARGET_LJARCH STREQUAL "x86")
  LJ_TEST_ARCH_VALUE(__SSE2__ 1)
  IF(__SSE2__1)
    SET(DASM_FLAGS ${DASM_FLAGS} -D SSE)
  SET(DASM_EXTRAS ${DASM_EXTRAS} -D SSE)
  ENDIF()
ENDIF()
IF(TARGET_LJARCH STREQUAL "ppc")
  LJ_TEST_ARCH_VALUE(LJ_ARCH_SQRT 1)
  IF(NOT LJ_ARCH_SQRT_1)
    SET(DASM_FLAGS ${DASM_FLAGS} -D SQRT)
  SET(DASM_EXTRAS ${DASM_EXTRAS} -D SQRT)
  ENDIF()
  LJ_TEST_ARCH_VALUE(LJ_ARCH_PPC64 1)
  IF(NOT LJ_ARCH_PPC64_1)
    SET(DASM_FLAGS ${DASM_FLAGS} -D GPR64)
  SET(DASM_EXTRAS ${DASM_EXTRAS} -D GPR64)
  ENDIF()
ENDIF()

IF(APPLE)
  SET(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DLUAJIT_UNWIND_EXTERNAL")
ELSEIF(NOT WIN32)
  IF(NOT LJ_NO_UNWIND_1)
    # Find out whether the target toolchain always generates unwind tables.
    MESSAGE(STATUS "Checking if the toolchain always generates unwind tables")
    SET(TOOLCHAIN_GENERATES_UNWIND_TABLES 0)
    SET(TMPUNWIND_DIR "${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/CMakeTmp")
    file(WRITE "${TMPUNWIND_DIR}/tmpunwind.c" "extern void b(void);int a(void){b();return 0;}")
    # This seems flimsy; it would be better to use something like CMake's try_compile but
    # there doesn't seem to be a way to avoid linking when using try_compile so this particular
    # code can't use it (at least without modifying the test code)
    execute_process(COMMAND "${CMAKE_C_COMPILER}" -c -x c "${TMPUNWIND_DIR}/tmpunwind.c" -o "${TMPUNWIND_DIR}/tmpunwind.o"
      RESULT_VARIABLE UNWIND_TEST_ERRORED)
    IF(UNWIND_TEST_ERRORED EQUAL 0)
      # Use STRINGS here so that CMake doesn't stop reading the file once it hits a NUL character.
      # Note: STRINGS skips all non-ASCII/binary bytes, but that's okay since we're only checking
      #       for the presence of some ASCII strings.
      file(STRINGS "${TMPUNWIND_DIR}/tmpunwind.o" TMPUNWIND_O)
      string(FIND "${TMPUNWIND_O}" "eh_frame" EH_FRAME_FOUND)
      string(FIND "${TMPUNWIND_O}" "__unwind_info" UNWIND_INFO_FOUND)
      IF(EH_FRAME_FOUND GREATER -1 OR UNWIND_INFO_FOUND GREATER -1)
        SET(TOOLCHAIN_GENERATES_UNWIND_TABLES 1)
      ENDIF()
    ENDIF()

    IF(TOOLCHAIN_GENERATES_UNWIND_TABLES)
      SET(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DLUAJIT_UNWIND_EXTERNAL")
      MESSAGE(STATUS "Toolchain does generate unwind tables")
    ELSE()
      MESSAGE(STATUS "Toolchain does not generate unwind tables")
    ENDIF()
  ENDIF()
ENDIF()


CHECK_LIBRARY_EXISTS(m sin "" MINILUA_USE_LIBM)

add_custom_command(OUTPUT ${LUAJIT_DIR}/src/luajit_relver.txt
  COMMAND git show -s --format=%ct > ${LUAJIT_DIR}/src/luajit_relver.txt
  WORKING_DIRECTORY ${LUAJIT_DIR}/src/
)

## Source Lists
SET(SRC_LJLIB
  ${LUAJIT_DIR}/src/lib_base.c
  ${LUAJIT_DIR}/src/lib_math.c
  ${LUAJIT_DIR}/src/lib_bit.c
  ${LUAJIT_DIR}/src/lib_string.c
  ${LUAJIT_DIR}/src/lib_table.c
  ${LUAJIT_DIR}/src/lib_io.c
  ${LUAJIT_DIR}/src/lib_os.c
  ${LUAJIT_DIR}/src/lib_package.c
  ${LUAJIT_DIR}/src/lib_debug.c
  ${LUAJIT_DIR}/src/lib_jit.c
  ${LUAJIT_DIR}/src/lib_ffi.c
  ${LUAJIT_DIR}/src/lib_buffer.c
)

SET(SRC_LIBAUX
  ${LUAJIT_DIR}/src/lib_aux.c
  ${LUAJIT_DIR}/src/lib_init.c
)
file (GLOB_RECURSE SRC_LJCORE   "${LUAJIT_DIR}/src/lj_*.c")
list (APPEND SRC_LJCORE ${SRC_LJLIB} ${SRC_LIBAUX})
file (GLOB_RECURSE SRC_BUILDVM_BASE  "${LUAJIT_DIR}/src/host/buildvm*.c")

## GENERATE / COMPILE PER VARIANT
# buildvm intentionally leaks (one-shot host tool). Under ASan that would
# fail the custom command with exit code 1 unless leak detection is off.
# Use TARGET_FILE so cmake -E env gets a real path (not a bare target name).
if(LUAJIT_ENABLE_FSANITIZE)
  set(BUILDVM_HOST_ENV ${CMAKE_COMMAND} -E env "ASAN_OPTIONS=detect_leaks=0")
else()
  set(BUILDVM_HOST_ENV)
endif()

# Avoid in-tree generated headers shadowing variant-local buildvm outputs.
# Quoted #include "buildvm_arch.h" in host/buildvm.c searches host/ FIRST, so a
# stale file left by plain `make -C luajit/src` (often with GCARENA/GCMARK) wins
# over variants/<name>/buildvm_arch.h and breaks classic buildvm-default with
# undeclared LJ_GC_GRAY / missing openuvtop.
foreach(_lj_gen_h
    lj_bcdef.h lj_ffdef.h lj_folddef.h lj_libdef.h lj_recdef.h
    host/buildvm_arch.h)
  if(EXISTS "${LUAJIT_DIR}/src/${_lj_gen_h}")
    message(STATUS "Removing stale ${LUAJIT_DIR}/src/${_lj_gen_h}")
    file(REMOVE "${LUAJIT_DIR}/src/${_lj_gen_h}")
  endif()
endforeach()

# Build-time guard: `make` in luajit/src can recreate host/buildvm_arch.h after
# configure. Every buildvm-* compile must see the variant-local header only.
set(LUAJIT_STALE_HOST_BUILDVM_ARCH "${LUAJIT_DIR}/src/host/buildvm_arch.h")
add_custom_target(luajit-clear-stale-host-buildvm-arch
  COMMAND ${CMAKE_COMMAND} -E rm -f "${LUAJIT_STALE_HOST_BUILDVM_ARCH}"
  COMMENT "Clear stale luajit/src/host/buildvm_arch.h (shadows variant-local)"
  VERBATIM
)

# The same trap applies to the six generated tables: `#include "lj_bcdef.h"` is
# quoted, so ${LUAJIT_DIR}/src wins over the variant directory. Per-variant guard
# (see cmake/clear_stale_generated_headers.cmake) removes a copy left by a manual
# `make -C luajit/src` and touches the variant tables so affected objects rebuild.
function(add_stale_generated_header_guard guard_target variant_binary_dir)
  add_custom_target(${guard_target}
    COMMAND ${CMAKE_COMMAND}
      "-DLUAJIT_DIR=${LUAJIT_DIR}"
      "-DVARIANT_DIR=${variant_binary_dir}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/clear_stale_generated_headers.cmake"
    COMMENT "Guard: no stale in-tree generated LuaJIT headers"
    VERBATIM)
endfunction()

function(add_buildvm_target_for_variant buildvm_target variant_binary_dir output_name mode)
  add_custom_command(OUTPUT "${variant_binary_dir}/${output_name}"
    COMMAND ${BUILDVM_HOST_ENV} $<TARGET_FILE:${buildvm_target}> -m ${mode} -o "${variant_binary_dir}/${output_name}" ${ARGN}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    DEPENDS ${buildvm_target} ${ARGN}
  )
endfunction()

# Derive the DynASM defines the way src/Makefile does (TARGET_TESTARCH ->
# DASM_AFLAGS), but per variant: the probe is compiled with the variant's own
# definitions, so LJ_HASGCMARK follows whatever lj_arch.h decided (an arena
# variant built with SYSMALLOC is not GCMARK) and the ABI flags follow the
# toolchain. The old hardcoded list also missed LJ_ABI_PAUTH,
# LJ_ABI_BRANCH_TRACK and LJ_ABI_SHADOW_STACK entirely.
#
# Outputs: <flags_var> (list of -D arguments) and <arch_var> (dasc base name:
# "x86" for a 64-bit target that does not use FR2 frames, like the Makefile's
# DASM_ARCH). Both are empty when the probe cannot run (cross-compiling), which
# makes the caller fall back to the previous static list.
function(luajit_probe_variant_dasm flags_var arch_var)
  set(_dir "${CMAKE_CURRENT_BINARY_DIR}/archprobe/${LJVAR_NAME}")
  file(MAKE_DIRECTORY "${_dir}")
  set(_src "${_dir}/dasm_probe.c")
  # Classic-GC-only LJ_OPT_* switches may arrive via CMAKE_C_FLAGS, which
  # try_run passes through. The arena variant cannot use them (lj_arch.h
  # rejects the combination), so undefine them before including the headers.
  set(_probe_undef "")
  list(FIND LJVAR_COMPILE_DEFINITIONS "LUAJIT_ENABLE_GCARENA" _probe_is_arena)
  if(NOT _probe_is_arena EQUAL -1)
    set(_probe_undef "#ifdef LUAJIT_ENABLE_GCARENA\n#undef LJ_OPT_TABLE_SWEEP\n#endif\n")
  endif()
  file(WRITE "${_src}" "${_probe_undef}
#include \"lj_obj.h\"  /* also pulls lj_arch.h; the layout values need the structs */
#include <stdio.h>
int main(void)
{
  printf(\"%s\", LJ_LE ? \"-D ENDIAN_LE\" : \"-D ENDIAN_BE\");
  if (LJ_ARCH_BITS == 64) printf(\" -D P64\");
#if LJ_HASJIT
  printf(\" -D JIT\");
#endif
#if LJ_HASFFI
  printf(\" -D FFI\");
#endif
#if LJ_DUALNUM
  printf(\" -D DUALNUM\");
#endif
#if LJ_ARCH_HASFPU
  printf(\" -D FPU\");
#endif
#if !LJ_ABI_SOFTFP
  printf(\" -D HFABI\");
#endif
#if LJ_NO_UNWIND
  printf(\" -D NO_UNWIND\");
#endif
#if LJ_ABI_PAUTH
  printf(\" -D PAUTH\");
#endif
#if LJ_ABI_BRANCH_TRACK
  printf(\" -D BRANCH_TRACK\");
#endif
#if LJ_ABI_SHADOW_STACK
  printf(\" -D SHADOW_STACK\");
#endif
#if LJ_HASGCMARK
  printf(\" -D LJ_HASGCMARK\");
#endif
#if LUA_COMPAT_TAILCALL_COUNT
  printf(\" -D LUA_COMPAT_TAILCALL_COUNT\");
#endif
#if LJ_OPT_TABLE_REMOVE
  printf(\" -D LJ_OPT_TABLE_REMOVE\");
#endif
#if LJ_OPT_JMPX
  printf(\" -D LJ_OPT_JMPX\");
#endif
#if LJ_TARGET_MIPSR6
  printf(\" -D MIPSR6\");
#endif
#if LJ_TARGET_IOS
  printf(\" -D IOS\");
#endif
  printf(\"\\n\");
  printf(\"ARCH=%s\\n\", (LJ_ARCH_BITS == 64 && !LJ_FR2) ? \"x86\" : \"\");
  /* Layout values the DynASM output bakes in (PC2PROTO/DISPATCH_GL/GG_G2DISP). */
  printf(\"LAYOUT=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\\n\",
         (unsigned)sizeof(GCproto), (unsigned)offsetof(GCproto, k),
         (unsigned)offsetof(GCproto, chunkname),
         (unsigned)offsetof(GCproto, sizekgc),
         (unsigned)offsetof(GCproto, sizekn),
         (unsigned)offsetof(GCproto, uv),
         (unsigned)offsetof(GCproto, flags),
         (unsigned)sizeof(global_State),
         (unsigned)offsetof(global_State, str),
         (unsigned)offsetof(global_State, cur_L),
         (unsigned)offsetof(global_State, jit_base));
  return 0;
}
")
  if(CMAKE_CROSSCOMPILING)
    message(STATUS "luajit_probe_variant_dasm: cross-compiling, keeping the static DynASM list")
    set(${flags_var} "" PARENT_SCOPE)
    set(${arch_var} "" PARENT_SCOPE)
    return()
  endif()
  # try_run inherits CMAKE_C_FLAGS but NOT the directory ADD_DEFINITIONS /
  # add_compile_definitions property (verified with a minimal CMake project),
  # so carry the effective directory definitions explicitly. Two sets, matching
  # the two real targets:
  #   lib  : directory defs + variant defs      (see target_compile_definitions)
  #   host : directory defs + TARGET_ARCH + variant defs (buildvm)
  get_directory_property(_probe_dir_defs COMPILE_DEFINITIONS)
  _luajit_dash_d(_lib_defs ${_probe_dir_defs} ${CMAKE_REQUIRED_DEFINITIONS}
                 ${LJVAR_COMPILE_DEFINITIONS})
  _luajit_dash_d(_host_defs ${_probe_dir_defs} ${CMAKE_REQUIRED_DEFINITIONS}
                 ${TARGET_ARCH} ${LJVAR_COMPILE_DEFINITIONS})
  function(_luajit_run_probe probe_out probe_layout probe_ok)
    try_run(_run_rc _compile_ok "${_dir}/build-${probe_out}"
      SOURCES "${_src}"
      COMPILE_DEFINITIONS ${ARGN}
      CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${LUAJIT_DIR}/src"
      COMPILE_OUTPUT_VARIABLE _cout
      RUN_OUTPUT_VARIABLE _out)
    if(NOT _compile_ok)
      # The probe uses the same definitions as the real targets: if it cannot
      # compile, the variant cannot either.
      message(FATAL_ERROR "luajit_probe_variant_dasm: probe does not compile for variant "
                          "'${LJVAR_NAME}' with ${ARGN}\n${_cout}")
    endif()
    if(NOT _run_rc EQUAL 0)
      message(WARNING "luajit_probe_variant_dasm: probe '${probe_out}' did not run for variant "
                      "'${LJVAR_NAME}' (rc='${_run_rc}'); keeping the static DynASM list")
      set(${probe_ok} FALSE PARENT_SCOPE)
      return()
    endif()
    string(REGEX MATCH "LAYOUT=([0-9,]+)" _lm "${_out}")
    set(${probe_out} "${_out}" PARENT_SCOPE)
    set(${probe_layout} "${CMAKE_MATCH_1}" PARENT_SCOPE)
    set(${probe_ok} TRUE PARENT_SCOPE)
  endfunction()

  _luajit_run_probe(_out _lib_layout _ok ${_lib_defs})
  if(NOT _ok)
    set(${flags_var} "" PARENT_SCOPE)
    set(${arch_var} "" PARENT_SCOPE)
    return()
  endif()
  # buildvm is compiled with TARGET_ARCH + the variant definitions; the layout it
  # bakes into the generated interpreter must equal the one the target C build
  # uses, otherwise every PC2PROTO/DISPATCH_GL displacement is off (this is the
  # failure that used to show up as a SIGSEGV in lj_BC_GGET for
  # -DLJ_DS_PUC51_DUMP=0, when GCproto shrank with the macro).
  _luajit_run_probe(_host_out _host_layout _host_ok ${_host_defs})
  if(_host_ok AND NOT _host_layout STREQUAL _lib_layout)
    message(FATAL_ERROR
      "luajit variant '${LJVAR_NAME}': buildvm layout ${_host_layout} != target layout "
      "${_lib_layout} (GCproto/global_State sizes or baked field offsets). The generated "
      "interpreter bakes these values, so a macro that changes them must be enabled for "
      "buildvm and the target alike.")
  endif()
  string(FIND "${_out}" "\n" _probe_nl)
  if(_probe_nl GREATER -1)
    string(SUBSTRING "${_out}" 0 ${_probe_nl} _flagline)
  else()
    set(_flagline "${_out}")
  endif()
  separate_arguments(_flags NATIVE_COMMAND "${_flagline}")
  string(REGEX MATCH "ARCH=([a-z0-9]*)" _archmatch "${_out}")
  set(${flags_var} "${_flags}" PARENT_SCOPE)
  set(${arch_var} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

option(LUAJIT_TEST_PRNG "Build host random source regressions." OFF)
function(add_luajit_variant)
  set(options INSTALL_SUPPORT_FILES)
  set(oneValueArgs NAME LIB_TARGET LIB_OUTPUT_NAME EXE_TARGET)
  set(multiValueArgs COMPILE_DEFINITIONS)
  cmake_parse_arguments(LJVAR "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

  foreach(req NAME LIB_TARGET LIB_OUTPUT_NAME EXE_TARGET)
    if(NOT DEFINED LJVAR_${req} OR LJVAR_${req} STREQUAL "")
      message(FATAL_ERROR "add_luajit_variant: missing required argument '${req}'")
    endif()
  endforeach()

  set(variant_binary_dir "${CMAKE_CURRENT_BINARY_DIR}/variants/${LJVAR_NAME}")
  set(variant_jit_dir "${variant_binary_dir}/jit")
  set(variant_dasm_flags ${DASM_FLAGS})
  set(variant_dasm_arch ${DASM_ARCH})
  file(MAKE_DIRECTORY "${variant_binary_dir}")
  file(MAKE_DIRECTORY "${variant_jit_dir}")
  file(COPY ${jit_files} DESTINATION "${variant_jit_dir}")

  luajit_probe_variant_dasm(_probe_dasm_flags _probe_dasm_arch)
  if(_probe_dasm_flags)
    # The probe is the complete Makefile-equivalent list; the arch extras
    # (WIN/SSE/SQRT/GPR64) are not macro-derived and stay on top.
    set(variant_dasm_flags ${_probe_dasm_flags} ${DASM_EXTRAS})
  else()
    # Probe unavailable (cross-compiling): previous heuristic.
    list(FIND LJVAR_COMPILE_DEFINITIONS "LUAJIT_ENABLE_GCARENA" variant_uses_gc_arena)
    if(NOT variant_uses_gc_arena EQUAL -1)
      list(APPEND variant_dasm_flags -D LJ_HASGCMARK)
    endif()
  endif()
  if(_probe_dasm_arch)
    set(variant_dasm_arch "${_probe_dasm_arch}")
  endif()

  list(FIND LJVAR_COMPILE_DEFINITIONS "LUAJIT_ENABLE_GCARENA" variant_is_gc_arena)
  # Same for the arena variant's own targets (see the probe above).
  set(variant_undef_opts)
  if(NOT variant_is_gc_arena EQUAL -1)
    if(MSVC)
      set(variant_undef_opts /ULJ_OPT_TABLE_SWEEP)
    else()
      set(variant_undef_opts -ULJ_OPT_TABLE_SWEEP)
    endif()
  endif()

  if(LJVAR_INSTALL_SUPPORT_FILES)
    install(
      DIRECTORY "${variant_jit_dir}"
      DESTINATION ${TARGET_MOD_DIR}/scripts
    )
  endif()

  set(minilua_target "minilua-${LJVAR_NAME}")
  add_executable(${minilua_target} ${LUAJIT_DIR}/src/host/minilua.c)
  target_compile_definitions(${minilua_target} PRIVATE ${TARGET_ARCH} ${LJVAR_COMPILE_DEFINITIONS})
  if(variant_undef_opts)
    target_compile_options(${minilua_target} PRIVATE ${variant_undef_opts})
  endif()
  target_include_directories(${minilua_target} PRIVATE
    ${LUAJIT_DIR}
    ${LUAJIT_DIR}/src
    "${variant_binary_dir}")
  if(MINILUA_USE_LIBM)
    target_link_libraries(${minilua_target} m)
  endif()

  set(variant_buildvm_arch_h "${variant_binary_dir}/buildvm_arch.h")
  add_custom_command(OUTPUT "${variant_buildvm_arch_h}"
    # Drop make-tree host/buildvm_arch.h so #include "buildvm_arch.h" cannot
    # pick the wrong (GCMARK) artifact when compiling this variant's buildvm.
    COMMAND ${CMAKE_COMMAND} -E rm -f "${LUAJIT_STALE_HOST_BUILDVM_ARCH}"
    COMMAND ${minilua_target} ${LUAJIT_DIR}/dynasm/dynasm.lua ${variant_dasm_flags} -o "${variant_buildvm_arch_h}" ${LUAJIT_DIR}/src/vm_${variant_dasm_arch}.dasc
    DEPENDS
      ${LUAJIT_DIR}/dynasm/dynasm.lua
      ${LUAJIT_DIR}/src/vm_${variant_dasm_arch}.dasc
      ${LUAJIT_DIR}/src/lj_arch.h
      ${LUAJIT_DIR}/src/lj_bc.h
      ${minilua_target}
  )

  set(variant_luajit_relver_txt "${variant_binary_dir}/luajit_relver.txt")
  add_custom_command(OUTPUT "${variant_luajit_relver_txt}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${LUAJIT_DIR}/src/luajit_relver.txt "${variant_luajit_relver_txt}"
    DEPENDS ${LUAJIT_DIR}/src/luajit_relver.txt
  )

  set(variant_luajit_h "${variant_binary_dir}/luajit.h")
  add_custom_command(OUTPUT "${variant_luajit_h}"
    COMMAND ${minilua_target} ${LUAJIT_DIR}/src/host/genversion.lua ${LUAJIT_DIR}/src/luajit_rolling.h "${variant_luajit_relver_txt}" "${variant_luajit_h}"
    DEPENDS ${LUAJIT_DIR}/src/host/genversion.lua ${minilua_target} "${variant_luajit_relver_txt}" ${LUAJIT_DIR}/src/luajit_rolling.h
    WORKING_DIRECTORY ${LUAJIT_DIR}/src/
  )

  set(variant_src_buildvm ${SRC_BUILDVM_BASE} "${variant_buildvm_arch_h}" "${variant_luajit_h}")
  set(buildvm_target "buildvm-${LJVAR_NAME}")
  add_executable(${buildvm_target} ${variant_src_buildvm})
  # Re-clear before every buildvm compile: suite `make` may recreate the file
  # between ninja steps without re-running the arch generation rule.
  add_dependencies(${buildvm_target} luajit-clear-stale-host-buildvm-arch)
  target_compile_definitions(${buildvm_target} PRIVATE ${TARGET_ARCH} ${LJVAR_COMPILE_DEFINITIONS})
  if(variant_undef_opts)
    target_compile_options(${buildvm_target} PRIVATE ${variant_undef_opts})
  endif()
  target_include_directories(${buildvm_target} PRIVATE
    "${variant_binary_dir}"
    ${LUAJIT_DIR}/src
    ${LUAJIT_DIR}/dynasm)

  if (WIN32)
    add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" lj_vm.obj peobj)
    set(variant_lj_vm_src "${variant_binary_dir}/lj_vm.obj")
  else ()
    add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" lj_vm.S ${LJVM_MODE})
    set(variant_lj_vm_src "${variant_binary_dir}/lj_vm.S")
  endif ()
  add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" lj_ffdef.h ffdef ${SRC_LJLIB})
  add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" lj_bcdef.h bcdef ${SRC_LJLIB})
  add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" lj_folddef.h folddef ${LUAJIT_DIR}/src/lj_opt_fold.c)
  add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" lj_recdef.h recdef ${SRC_LJLIB})
  add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" lj_libdef.h libdef ${SRC_LJLIB})
  add_buildvm_target_for_variant(${buildvm_target} "${variant_binary_dir}" vmdef.lua vmdef ${SRC_LJLIB})

  set(variant_vmdef_lua "${variant_binary_dir}/vmdef.lua")
  if(LUA_COMPAT_ARG51_ON)
    foreach(_case arg_replace arg_template)
      set(_script "${LUAJIT_DIR}/test/compat51/${_case}.lua")
      # These scripts inspect bytecode and traces only when the JIT is on.
      if(NOT LJ_HASJIT_1 OR LJ_HAS_JITUTIL)
        add_test(NAME ${LJVAR_EXE_TARGET}_${_case}
          COMMAND ${LJVAR_EXE_TARGET} "${_script}" "${variant_vmdef_lua}")
      endif()
      if(LJ_HASJIT_1)
        add_test(NAME ${LJVAR_EXE_TARGET}_${_case}_jit_off
          COMMAND ${LJVAR_EXE_TARGET} -joff "${_script}" "${variant_vmdef_lua}")
      endif()
    endforeach()
  endif()

  set(case_test "${LUAJIT_DIR}/test/compat51/string_case.lua")
  add_test(NAME ${LJVAR_EXE_TARGET}_string_case
    COMMAND ${LJVAR_EXE_TARGET} "${case_test}")
  if(LJ_HASJIT_1)
    add_test(NAME ${LJVAR_EXE_TARGET}_string_case_jit_off
      COMMAND ${LJVAR_EXE_TARGET} -joff "${case_test}")
    if(LJ_HAS_JITUTIL)
      add_test(NAME ${LJVAR_EXE_TARGET}_string_case_ir
        COMMAND ${LJVAR_EXE_TARGET} "${LUAJIT_DIR}/test/test_jit_string_case.lua"
                "${variant_vmdef_lua}" "$<IF:$<BOOL:${LJ_OPT_STRING_CASE_ON}>,on,off>")
    endif()
  endif()

  add_stale_generated_header_guard("clear-stale-headers-${LJVAR_NAME}" "${variant_binary_dir}")

  set(variant_deps
    ${variant_lj_vm_src}
    "${variant_binary_dir}/lj_ffdef.h"
    "${variant_binary_dir}/lj_bcdef.h"
    "${variant_binary_dir}/lj_libdef.h"
    "${variant_binary_dir}/lj_recdef.h"
    "${variant_binary_dir}/lj_folddef.h"
    "${variant_vmdef_lua}")

  if(LJVAR_INSTALL_SUPPORT_FILES)
    install(FILES "${variant_vmdef_lua}" DESTINATION ${TARGET_MOD_DIR}/scripts/jit)
  endif()

  if(WITH_SHARED_LUA)
    if(WITH_AMALG)
      add_library(${LJVAR_LIB_TARGET} SHARED ${LUAJIT_DIR}/src/ljamalg.c ${variant_deps})
    else()
      add_library(${LJVAR_LIB_TARGET} SHARED ${SRC_LJCORE} ${variant_deps})
    endif()
    set_target_properties(${LJVAR_LIB_TARGET} PROPERTIES OUTPUT_NAME "${LJVAR_LIB_OUTPUT_NAME}")
  else()
    if(WITH_AMALG)
      add_library(${LJVAR_LIB_TARGET} STATIC ${LUAJIT_DIR}/src/ljamalg.c ${variant_deps})
    else()
      add_library(${LJVAR_LIB_TARGET} STATIC ${SRC_LJCORE} ${variant_deps})
    endif()
    if(LJVAR_NAME STREQUAL "default")
      set(variant_static_output_name "luajit")
    else()
      set(variant_static_output_name "${LJVAR_LIB_OUTPUT_NAME}")
    endif()
    set_target_properties(${LJVAR_LIB_TARGET} PROPERTIES
      PREFIX "lib" IMPORT_PREFIX "lib" OUTPUT_NAME "${variant_static_output_name}")
  endif()

  add_dependencies(${LJVAR_LIB_TARGET} clear-stale-headers-${LJVAR_NAME})
  target_compile_definitions(${LJVAR_LIB_TARGET} PRIVATE DO_LUA_INIT ${LJVAR_COMPILE_DEFINITIONS})
  if(variant_undef_opts)
    # Consumers such as stack-oom-arenagc also include the VM's internal headers.
    target_compile_options(${LJVAR_LIB_TARGET} PUBLIC ${variant_undef_opts})
  endif()
  target_include_directories(${LJVAR_LIB_TARGET} PRIVATE
    "${variant_binary_dir}"
    ${LUAJIT_DIR}/src
    ${LUAJIT_DIR}/dynasm)
  target_link_libraries(${LJVAR_LIB_TARGET} ${LIBS})
  if(LUAJIT_ENABLE_FSANITIZE)
    if(NOT MSVC)
      target_compile_options(${LJVAR_LIB_TARGET} PRIVATE -fsanitize=address)
      target_link_options(${LJVAR_LIB_TARGET} PRIVATE -fsanitize=address)
    else()
      target_compile_options(${LJVAR_LIB_TARGET} PRIVATE /fsanitize=address)
      target_link_options(${LJVAR_LIB_TARGET} PRIVATE /fsanitize=address)
    endif()
  endif()
  # Package VMs under Mod/deps (CMAKE_INSTALL_PREFIX = Mod/)
  if(LUAJIT_TEST_PRNG)
    set(prng_test prng-hook-${LJVAR_NAME})
    add_executable(${prng_test} test/ds/prng_hook.c)
    target_include_directories(${prng_test} PRIVATE "${LUAJIT_DIR}/src")
    target_link_libraries(${prng_test} PRIVATE ${LJVAR_LIB_TARGET} ${LIBS})
    if(LUAJIT_ENABLE_FSANITIZE AND NOT MSVC)
      target_link_options(${prng_test} PRIVATE -fsanitize=address)
    endif()
    add_test(NAME ${prng_test}-interp COMMAND ${prng_test} 0)
    if(LJ_HASJIT_1 AND LJ_HAS_JITUTIL)
      add_test(NAME ${prng_test}-jit COMMAND ${prng_test} 1)
    endif()
  endif()

  install(TARGETS ${LJVAR_LIB_TARGET}
    RUNTIME DESTINATION deps COMPONENT plugins
    LIBRARY DESTINATION deps COMPONENT plugins)

  if(WIN32)
    add_executable(${LJVAR_EXE_TARGET} ${LUAJIT_DIR}/src/luajit.c)
    target_compile_definitions(${LJVAR_EXE_TARGET} PRIVATE LUA_BUILD_AS_DLL LJ_DS_DEBUG_GETINFO_PATCH=0 ${LJVAR_COMPILE_DEFINITIONS})
    if(variant_undef_opts)
      target_compile_options(${LJVAR_EXE_TARGET} PRIVATE ${variant_undef_opts})
    endif()
    target_include_directories(${LJVAR_EXE_TARGET} PRIVATE
      "${variant_binary_dir}"
      ${LUAJIT_DIR}/src
      ${LUAJIT_DIR}/dynasm)
    target_link_libraries(${LJVAR_EXE_TARGET} ${LJVAR_LIB_TARGET} ${LIBS})
  else()
    if(WITH_AMALG)
      add_executable(${LJVAR_EXE_TARGET} ${LUAJIT_DIR}/src/luajit.c ${LUAJIT_DIR}/src/ljamalg.c ${variant_deps})
      # When using WITH_AMALG, compile the executable after the variant library
      # to avoid concurrent ljamalg.c builds for the same variant.
      add_dependencies(${LJVAR_EXE_TARGET} ${LJVAR_LIB_TARGET})
    else()
      add_executable(${LJVAR_EXE_TARGET} ${LUAJIT_DIR}/src/luajit.c ${SRC_LJCORE} ${variant_deps})
    endif()
    target_link_libraries(${LJVAR_EXE_TARGET} ${LIBS})
    set_target_properties(${LJVAR_EXE_TARGET} PROPERTIES ENABLE_EXPORTS ON)
  endif()

  if(LJ_HAS_JITUTIL AND TARGET_LJARCH STREQUAL "x64")
    set(jmpx_test "${LUAJIT_DIR}/test/compat51/jmpx.lua"
        "${variant_vmdef_lua}" "${LUAJIT_DIR}/src/jit/bc.lua" ${_lj_jmpx_mode})
    add_test(NAME ${LJVAR_EXE_TARGET}_jmpx
      COMMAND ${LJVAR_EXE_TARGET} ${jmpx_test})
    if(LJ_HASJIT_1)
      add_test(NAME ${LJVAR_EXE_TARGET}_jmpx_jit_off
        COMMAND ${LJVAR_EXE_TARGET} -joff ${jmpx_test})
    endif()
  endif()

  if(LJ_HASJIT_1 AND LJ_HASFFI_1 AND TARGET_LJARCH MATCHES "^(x86|x64)$")
    set(xload_test "${LUAJIT_DIR}/test/test_jit_xload_barrier.lua")
    add_test(NAME ${LJVAR_EXE_TARGET}_xload_barrier
      COMMAND ${LJVAR_EXE_TARGET} -jon "${xload_test}")
    set_tests_properties(${LJVAR_EXE_TARGET}_xload_barrier PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME ${LJVAR_EXE_TARGET}_xload_barrier_jit_off
      COMMAND ${LJVAR_EXE_TARGET} -joff "${xload_test}")
  endif()

  if(LUA_COMPAT_STRFMT_ON)
    set(_format51 "${LUAJIT_DIR}/test/compat51/format51.lua")
    set(_format51_off)
    if(LJ_HASJIT_1)
      set(_format51_off -joff)
      add_test(NAME ${LJVAR_EXE_TARGET}_compat51_format51_jit
        COMMAND ${LJVAR_EXE_TARGET} -E -jon "${_format51}" jit)
      set_tests_properties(${LJVAR_EXE_TARGET}_compat51_format51_jit PROPERTIES LABELS luajit_compat51)
      if(LJ_HAS_JITUTIL)
        add_test(NAME ${LJVAR_EXE_TARGET}_compat51_format51_dump
          COMMAND ${LJVAR_EXE_TARGET} -E -jon "${LUAJIT_DIR}/test/compat51/format51_dump.lua"
                  "${variant_vmdef_lua}" "${LUAJIT_DIR}/src/jit/dump.lua"
                  "${variant_binary_dir}/format51.dump")
        set_tests_properties(${LJVAR_EXE_TARGET}_compat51_format51_dump PROPERTIES
          LABELS luajit_compat51 SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "VM handler failed")
      endif()
    endif()
    add_test(NAME ${LJVAR_EXE_TARGET}_compat51_format51_interp
      COMMAND ${LJVAR_EXE_TARGET} -E ${_format51_off} "${_format51}" interp)
    set_tests_properties(${LJVAR_EXE_TARGET}_compat51_format51_interp PROPERTIES LABELS luajit_compat51)
  endif()

  set(pattern_test "${LUAJIT_DIR}/test/compat51/string_patterns.lua")
  add_test(NAME ${LJVAR_EXE_TARGET}_string_patterns
    COMMAND ${LJVAR_EXE_TARGET} "${pattern_test}")
  if(LJ_HASJIT_1)
    add_test(NAME ${LJVAR_EXE_TARGET}_string_patterns_jit_off
      COMMAND ${LJVAR_EXE_TARGET} -joff "${pattern_test}")
    if(LJ_OPT_STRING_PATTERNS_ON AND LJ_HAS_JITUTIL)
      add_test(NAME ${LJVAR_EXE_TARGET}_string_patterns_ir
        COMMAND ${LJVAR_EXE_TARGET} "${LUAJIT_DIR}/test/test_jit_string_patterns.lua"
                "${variant_vmdef_lua}")
    endif()
  endif()

  add_dependencies(${LJVAR_EXE_TARGET} clear-stale-headers-${LJVAR_NAME})
  target_compile_definitions(${LJVAR_EXE_TARGET} PRIVATE LJ_DS_DEBUG_GETINFO_PATCH=0 ${LJVAR_COMPILE_DEFINITIONS})
  if(variant_undef_opts)
    target_compile_options(${LJVAR_EXE_TARGET} PRIVATE ${variant_undef_opts})
  endif()
  target_include_directories(${LJVAR_EXE_TARGET} PRIVATE
    "${variant_binary_dir}"
    ${LUAJIT_DIR}/src
    ${LUAJIT_DIR}/dynasm)

  if(LJ_OPT_TABLE_REMOVE_ON)
    set(remove_test "${LUAJIT_DIR}/test/compat51/table_remove.lua")
    add_test(NAME ${LJVAR_EXE_TARGET}_table_remove
      COMMAND ${LJVAR_EXE_TARGET} "${remove_test}")
    if(LJ_HASJIT_1)
      add_test(NAME ${LJVAR_EXE_TARGET}_table_remove_jit_off
        COMMAND ${LJVAR_EXE_TARGET} -joff "${remove_test}")
      if(LJ_HAS_JITUTIL)
        add_test(NAME ${LJVAR_EXE_TARGET}_table_remove_ir
          COMMAND ${LJVAR_EXE_TARGET} "${LUAJIT_DIR}/test/test_jit_table_remove.lua" "${variant_vmdef_lua}")
      endif()
    endif()
  elseif(LJ_HASJIT_1 AND LJ_HAS_JITUTIL)
    # With the optimization disabled the original Lua builtin has bytecode.
    add_test(NAME ${LJVAR_EXE_TARGET}_table_remove_original
      COMMAND ${LJVAR_EXE_TARGET} -e "assert(require('jit.util').funcinfo(table.remove).bytecodes)")
  endif()
endfunction()

# Classic GC + ASan: SYSMALLOC so the system allocator is visible to ASan.
# Arena GC deliberately omits SYSMALLOC (see FSANITIZE block above).
set(LUAJIT_DEFAULT_VARIANT_DEFS)
if(LJ_OPT_TABLE_SWEEP)
  list(APPEND LUAJIT_DEFAULT_VARIANT_DEFS LJ_OPT_TABLE_SWEEP=1)
endif()
if(LUAJIT_ENABLE_FSANITIZE)
  list(APPEND LUAJIT_DEFAULT_VARIANT_DEFS LUAJIT_USE_SYSMALLOC)
endif()

add_luajit_variant(
  NAME default
  LIB_TARGET luajit-5.1
  LIB_OUTPUT_NAME lua51DS
  EXE_TARGET luajit
  INSTALL_SUPPORT_FILES
  COMPILE_DEFINITIONS ${LUAJIT_DEFAULT_VARIANT_DEFS}
)

add_luajit_variant(
  NAME arenagc
  LIB_TARGET luajit-5.1-arenagc
  LIB_OUTPUT_NAME lua51DS_arenagc
  EXE_TARGET luajit-arenagc
  COMPILE_DEFINITIONS LUAJIT_ENABLE_GCARENA
)

# Both C tests inspect classic GC state. Only the cursor test needs the 17 chains.
if(LJ_HASGCARENA_0)
  set(_sweep_tests table_sweep_close)
  if(LJ_OPT_TABLE_SWEEP_ON)
    list(APPEND _sweep_tests table_sweep)
  endif()
  foreach(_case IN LISTS _sweep_tests)
    set(_target luajit_gc_${_case})
    add_executable(${_target} test/gc/${_case}.c)
    target_compile_definitions(${_target} PRIVATE ${LUAJIT_DEFAULT_VARIANT_DEFS})
    target_include_directories(${_target} PRIVATE "${LUAJIT_DIR}/src")
    target_link_libraries(${_target} PRIVATE luajit-5.1)
    if(LUAJIT_ENABLE_FSANITIZE AND NOT MSVC)
      target_link_options(${_target} PRIVATE -fsanitize=address)
    endif()
    add_test(NAME ${_target} COMMAND ${_target})
    set_tests_properties(${_target} PROPERTIES LABELS luajit_gc TIMEOUT 30)
  endforeach()
  set(_sweep_script "${LUAJIT_DIR}/test/gc/table_sweep_assert.lua")
  add_test(NAME luajit_gc_table_sweep_lua COMMAND luajit "${_sweep_script}")
  set_tests_properties(luajit_gc_table_sweep_lua PROPERTIES LABELS luajit_gc TIMEOUT 30)
  if(LJ_HASJIT_1)
    add_test(NAME luajit_gc_table_sweep_lua_jit_off COMMAND luajit -joff "${_sweep_script}")
    set_tests_properties(luajit_gc_table_sweep_lua_jit_off PROPERTIES LABELS luajit_gc TIMEOUT 30)
  endif()
endif()

# Self-checking Lua 5.1 compat scripts (test/compat51): each asserts and exits
# non-zero on failure. The implicit vararg 'arg' (LUA_COMPAT_VARARG) cases;
# function_args_alloc pins that an unreferenced 'arg' is never built.
# str_order51 pins Lua 5.1 pairs() order for string keys (expected output from
# a stock Lua 5.1); str_intern_collide pins the intern-chain collision fallback.
# getlocal_tail_frame and tailcall_debug pin the debug API over virtual tail
# levels: tailcall_debug raises the traceback that luaL_traceback() renders, so
# it also trips the assertion VM when the walk touches a tail level's nil
# function (hot-path review item C).
# str_escapes pins Lua 5.1 escape lexing: unknown escapes keep the character
# (LUA_COMPAT_LEX_XESC), '\x'/'\u'/'\z' stay literal (LUA_COMPAT_LEX_UNICODE
# off), and an out-of-range decimal escape reports the 5.1 wording.
set(_lj_arg_mode legacy)
if(LUA_COMPAT_ARG51_ON)
  set(_lj_arg_mode puc51)
elseif(LUA_COMPAT_VARARG_N_ON)
  set(_lj_arg_mode legacy_n)
endif()
set(LUAJIT_ARG51_PEER "" CACHE FILEPATH
    "Optional unpatched LuaJIT executable with matching bytecode version and frame layout")
foreach(_lj_arg_vm luajit luajit-arenagc)
  set(_lj_arg_test "${LUAJIT_DIR}/test/compat51/implicit_arg.lua")
  add_test(NAME ${_lj_arg_vm}_implicit_arg
    COMMAND ${_lj_arg_vm} "${_lj_arg_test}" ${_lj_arg_mode})
  if(NOT LUAJIT_DISABLE_JIT)
    add_test(NAME ${_lj_arg_vm}_implicit_arg_jit_off
      COMMAND ${_lj_arg_vm} -joff "${_lj_arg_test}" ${_lj_arg_mode})
  endif()
  if(LUA_COMPAT_ARG51_ON)
    set(_arg_bc "${LUAJIT_DIR}/test/compat51/arg_bytecode.lua")
    add_test(NAME ${_lj_arg_vm}_arg_bytecode COMMAND ${_lj_arg_vm} "${_arg_bc}")
    if(LUAJIT_ARG51_PEER)
      set(_modes default)
      if(NOT LUAJIT_DISABLE_JIT)
        list(APPEND _modes interpreter)
      endif()
      foreach(_mode IN LISTS _modes)
        set(_name "${_lj_arg_vm}_arg_cross_${_mode}")
        add_test(NAME ${_name} COMMAND "${CMAKE_COMMAND}"
          "-DVM=$<TARGET_FILE:${_lj_arg_vm}>" "-DPEER=${LUAJIT_ARG51_PEER}"
          "-DSCRIPT=${_arg_bc}" "-DPREFIX=${CMAKE_CURRENT_BINARY_DIR}/${_name}-"
          "-DJIT_FLAG=$<$<STREQUAL:${_mode},interpreter>:-joff>"
          -P "${LUAJIT_DIR}/test/compat51/arg_bytecode.cmake")
      endforeach()
    endif()
  endif()
endforeach()

foreach(_lj_compat51_case arg_bug function_args function_args_alloc
        function_args_closure function_args_debug function_args_main_chunk
        getlocal_tail_frame load_eof_retry minmax stdlib51 str_escapes str_order51
        str_intern_collide tailcall_debug)
  if(LUAJIT_DISABLE_JIT AND
      _lj_compat51_case MATCHES "^(function_args_alloc|str_order51)$")
    continue() # These unrelated scripts explicitly enable the JIT engine.
  endif()
  if(NOT LUA_COMPAT_TAILCALL_COUNT_ON AND
      _lj_compat51_case MATCHES "^(getlocal_tail_frame|tailcall_debug)$")
    continue() # These cases explicitly require virtual tail frames.
  endif()
  if(NOT LUA_COMPAT_MINMAX_ON AND _lj_compat51_case STREQUAL "minmax")
    continue() # Requires LUA_COMPAT_MINMAX (x86/x64 with Lua 5.1 compat).
  endif()
  if(NOT LUA_COMPAT_STDLIB51_ON AND _lj_compat51_case STREQUAL "stdlib51")
    continue() # Requires LJ_DS with LUA_COMPAT_MATH and LUA_COMPAT_SETN.
  endif()
  set(_lj_args)
  if(_lj_compat51_case MATCHES "^(arg_bug|function_args.*)$")
    set(_lj_args ${_lj_arg_mode})
  endif()
  add_test(NAME luajit_compat51_${_lj_compat51_case}
    COMMAND luajit ${LUAJIT_DIR}/test/compat51/${_lj_compat51_case}.lua ${_lj_args})
  set_tests_properties(luajit_compat51_${_lj_compat51_case} PROPERTIES
    WORKING_DIRECTORY ${LUAJIT_DIR}
    LABELS luajit_compat51)
endforeach()

# open_math.c checks that luaopen_math alone registers math.mod (PR #7).
if(LUA_COMPAT_OPEN_MATH_ON)
  add_executable(compat51-open-math test/compat51/open_math.c)
  target_include_directories(compat51-open-math PRIVATE "${LUAJIT_DIR}/src")
  target_link_libraries(compat51-open-math PRIVATE luajit-5.1)
  add_test(NAME luajit_compat51_open_math COMMAND compat51-open-math)
  set_tests_properties(luajit_compat51_open_math PROPERTIES
    LABELS luajit_compat51)
endif()

# Partial lua_getinfo() queries must preserve all fields that were not requested.
add_executable(compat51-getinfo-preserve test/compat51/getinfo_preserve.c)
target_include_directories(compat51-getinfo-preserve PRIVATE "${LUAJIT_DIR}/src")
target_link_libraries(compat51-getinfo-preserve PRIVATE luajit-5.1)
if(LJ_DS_DEBUG_GETINFO_PATCH_ON)
  target_compile_definitions(compat51-getinfo-preserve PRIVATE TEST_GETINFO_GAME)
endif()
if(LUAJIT_ENABLE_FSANITIZE AND NOT MSVC)
  target_compile_options(compat51-getinfo-preserve PRIVATE -fsanitize=address)
  target_link_options(compat51-getinfo-preserve PRIVATE -fsanitize=address)
endif()
add_test(NAME luajit_compat51_getinfo_preserve COMMAND compat51-getinfo-preserve)
set_tests_properties(luajit_compat51_getinfo_preserve PROPERTIES
  LABELS luajit_compat51 TIMEOUT 30)

if(LUA_COMPAT_MINMAX_ON AND NOT LUAJIT_DISABLE_JIT)
  add_test(NAME luajit_compat51_minmax_joff
    COMMAND luajit -joff ${LUAJIT_DIR}/test/compat51/minmax.lua)
  set_tests_properties(luajit_compat51_minmax_joff PROPERTIES
    WORKING_DIRECTORY ${LUAJIT_DIR}
    LABELS luajit_compat51)
endif()

# Tail-call compatibility is guaranteed only for interpreted functions.
if(LUA_COMPAT_TAILCALL_COUNT_ON)
  foreach(_lj_tailcall_vm luajit luajit-arenagc)
    add_test(NAME ${_lj_tailcall_vm}_compat51_tailcall_count
      COMMAND ${_lj_tailcall_vm} ${LUAJIT_DIR}/test/compat51/tailcall_count.lua)
    set_tests_properties(${_lj_tailcall_vm}_compat51_tailcall_count PROPERTIES
      WORKING_DIRECTORY ${LUAJIT_DIR}
      LABELS luajit_compat51)
    add_test(NAME ${_lj_tailcall_vm}_compat51_tailcall_depth
      COMMAND ${_lj_tailcall_vm} ${LUAJIT_DIR}/test/compat51/tailcall_depth.lua)
    set_tests_properties(${_lj_tailcall_vm}_compat51_tailcall_depth PROPERTIES
      WORKING_DIRECTORY ${LUAJIT_DIR}
      LABELS luajit_compat51 TIMEOUT 120)
  endforeach()
endif()

# Retained C-tail frames must keep local/upvalue aliases in both GC variants.
foreach(_lj_upvalue_vm luajit luajit-arenagc)
  set(_lj_upvalue_mode)
  if(NOT LUA_COMPAT_TAILCALL_CFRAME_ON)
    set(_lj_upvalue_mode stock)
  endif()
  add_test(NAME ${_lj_upvalue_vm}_compat51_tailcall_upvalue
    COMMAND ${_lj_upvalue_vm} ${LUAJIT_DIR}/test/compat51/tailcall_upvalue.lua
      ${_lj_upvalue_mode} ${_lj_jmpx_mode})
  set_tests_properties(${_lj_upvalue_vm}_compat51_tailcall_upvalue PROPERTIES
    WORKING_DIRECTORY ${LUAJIT_DIR} LABELS luajit_compat51 TIMEOUT 30)
endforeach()

foreach(_lj_hook_vm luajit luajit-arenagc)
  set(_lj_hook_modes)
  if(NOT LUA_COMPAT_TAILCALL_COUNT_ON)
    list(APPEND _lj_hook_modes nocount)
  endif()
  if(NOT LUA_COMPAT_TAILCALL_CFRAME_ON)
    list(APPEND _lj_hook_modes nocframe)
  endif()
  add_test(NAME ${_lj_hook_vm}_compat51_tailcall_hooks
    COMMAND ${_lj_hook_vm} ${LUAJIT_DIR}/test/compat51/tailcall_hooks.lua
      ${_lj_hook_modes})
  set_tests_properties(${_lj_hook_vm}_compat51_tailcall_hooks PROPERTIES
    WORKING_DIRECTORY ${LUAJIT_DIR} LABELS luajit_compat51 TIMEOUT 30)
endforeach()

# DS engine API scripts (test/ds): lua_gc LUA_GCSTEPTIME/LUA_GCSTEP2
# time-sliced GC cycles complete, collect and run finalizers.
foreach(_lj_ds_case gc_steptime)
  add_test(NAME luajit_ds_${_lj_ds_case}
    COMMAND luajit ${LUAJIT_DIR}/test/ds/${_lj_ds_case}.lua)
  set_tests_properties(luajit_ds_${_lj_ds_case} PROPERTIES
    WORKING_DIRECTORY ${LUAJIT_DIR}
    LABELS luajit_ds)
endforeach()

if(LUAJIT_TEST_TAILCALL)
  add_subdirectory(test/tailcall)
  add_subdirectory(test/hooks)
endif()

option(LUAJIT_TEST_STACK_OOM "Build moving-allocator stack OOM regressions." OFF)
if(LUAJIT_TEST_STACK_OOM)
  foreach(_lj_oom_variant default arenagc)
    if(_lj_oom_variant STREQUAL "default")
      set(_lj_oom_lib luajit-5.1)
    else()
      set(_lj_oom_lib luajit-5.1-arenagc)
    endif()
    add_executable(stack-oom-${_lj_oom_variant} test/stack_oom.c)
    target_include_directories(stack-oom-${_lj_oom_variant} PRIVATE "${LUAJIT_DIR}/src")
    if(_lj_oom_variant STREQUAL "arenagc")
      target_compile_definitions(stack-oom-${_lj_oom_variant} PRIVATE LUAJIT_ENABLE_GCARENA)
    endif()
    target_link_libraries(stack-oom-${_lj_oom_variant} PRIVATE ${_lj_oom_lib})
    set_target_properties(stack-oom-${_lj_oom_variant} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME luajit_${_lj_oom_variant}_stack_oom COMMAND stack-oom-${_lj_oom_variant})
    set_tests_properties(luajit_${_lj_oom_variant}_stack_oom PROPERTIES
      LABELS luajit_stack_oom TIMEOUT 30)
  endforeach()
endif()

# Windows ETW JIT symbol integration tests: real ETW sessions in both GC
# variants. Exit code 77 means "no privilege for a trace session" and is the
# only skippable outcome; a missing/mismatched event fails.
option(LUAJIT_TEST_ETW "Build Windows ETW symbol integration tests." OFF)
if(LUAJIT_TEST_ETW)
  if(WIN32 AND NOT LUAJIT_DISABLE_JIT AND LUAJIT_ENABLE_ETW)
    foreach(_lj_etw_variant default arenagc)
      if(_lj_etw_variant STREQUAL "default")
        set(_lj_etw_lib luajit-5.1)
      else()
        set(_lj_etw_lib luajit-5.1-arenagc)
      endif()
      add_executable(etw-symbols-${_lj_etw_variant} test/etw_symbols.c)
      target_include_directories(etw-symbols-${_lj_etw_variant} PRIVATE "${LUAJIT_DIR}/src")
      if(_lj_etw_variant STREQUAL "arenagc")
        target_compile_definitions(etw-symbols-${_lj_etw_variant} PRIVATE LUAJIT_ENABLE_GCARENA)
      endif()
      target_link_libraries(etw-symbols-${_lj_etw_variant} PRIVATE ${_lj_etw_lib} advapi32)
      set_target_properties(etw-symbols-${_lj_etw_variant} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
      add_test(NAME luajit_${_lj_etw_variant}_etw_symbols
        COMMAND etw-symbols-${_lj_etw_variant})
      set_tests_properties(luajit_${_lj_etw_variant}_etw_symbols PROPERTIES
        LABELS luajit_etw TIMEOUT 120 SKIP_RETURN_CODE 77)
    endforeach()
  else()
    message(STATUS "LUAJIT_TEST_ETW ignored: needs WIN32, JIT and -DLUAJIT_ENABLE_ETW=ON")
  endif()
endif()

MACRO(LUAJIT_add_custom_commands luajit_target)
  SET(target_srcs "")
  FOREACH(file ${ARGN})
    IF(${file} MATCHES ".*\\.lua$")
      if(NOT IS_ABSOLUTE ${file})
        set(file "${CMAKE_CURRENT_SOURCE_DIR}/${file}")
      endif()
      set(source_file ${file})
      string(LENGTH ${CMAKE_SOURCE_DIR} _luajit_source_dir_length)
      string(LENGTH ${file} _luajit_file_length)
      math(EXPR _begin "${_luajit_source_dir_length} + 1")
      math(EXPR _stripped_file_length "${_luajit_file_length} - ${_luajit_source_dir_length} - 1")
      string(SUBSTRING ${file} ${_begin} ${_stripped_file_length} stripped_file)

      set(generated_file "${CMAKE_BINARY_DIR}/jitted_tmp/${luajit_target}/${stripped_file}_generated${CMAKE_C_OUTPUT_EXTENSION}")

      add_custom_command(
        OUTPUT ${generated_file}
        MAIN_DEPENDENCY ${source_file}
        DEPENDS ${luajit_target}
        COMMAND ${luajit_target}
        ARGS -bg
          ${source_file}
          ${generated_file}
        COMMENT "Building Luajitted ${source_file}: ${generated_file}"
      )

      get_filename_component(basedir ${generated_file} PATH)
      file(MAKE_DIRECTORY ${basedir})

      set(target_srcs ${target_srcs} ${generated_file})
      set_source_files_properties(
        ${generated_file}
        properties
        external_object true # this is an object file
        generated true        # to say that "it is OK that the obj-files do not exist before build time"
      )
    ELSE()
      set(target_srcs ${target_srcs} ${file})
    ENDIF(${file} MATCHES ".*\\.lua$")
  ENDFOREACH(file)
ENDMACRO()

MACRO(LUA_ADD_EXECUTABLE luajit_target)
  LUAJIT_add_custom_commands(${luajit_target} ${ARGN})
  add_executable(${luajit_target} ${target_srcs})
ENDMACRO(LUA_ADD_EXECUTABLE luajit_target)

if(LJ_ITERATION_TESTS_ON AND LJ_HASJIT_1)
  foreach(_variant default arenagc)
    set(_vm luajit)
    if(_variant STREQUAL "arenagc")
      set(_vm luajit-arenagc)
    endif()
    foreach(_mode off on)
      if(LJ_HAS_JITUTIL)
        add_test(NAME iteration_${_variant}_${_mode}
          COMMAND ${_vm} -j${_mode} ${LUAJIT_DIR}/test/iteration/regression.lua
            ${CMAKE_CURRENT_BINARY_DIR}/variants/${_variant}/vmdef.lua)
      endif()
      add_test(NAME constructors_${_variant}_${_mode}
        COMMAND ${_vm} -j${_mode} ${LUAJIT_DIR}/test/iteration/constructors.lua)
      add_test(NAME deadkey_${_variant}_${_mode}
        COMMAND ${_vm} -j${_mode} ${LUAJIT_DIR}/test/iteration/deadkey.lua
          $<IF:$<BOOL:${LUA_COMPAT_DEADKEY_ON}>,on,off>)
    endforeach()
  endforeach()
endif()
