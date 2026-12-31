/*
** Target architecture selection.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_ARCH_H
#define _LJ_ARCH_H

#include "lua.h"

/* -- Target definitions -------------------------------------------------- */

/* Target endianess. */
#define LUAJIT_LE	0
#define LUAJIT_BE	1

/* Target architectures. */
#define LUAJIT_ARCH_X86		1
#define LUAJIT_ARCH_x86		1
#define LUAJIT_ARCH_X64		2
#define LUAJIT_ARCH_x64		2
#define LUAJIT_ARCH_ARM		3
#define LUAJIT_ARCH_arm		3
#define LUAJIT_ARCH_ARM64	4
#define LUAJIT_ARCH_arm64	4
#define LUAJIT_ARCH_PPC		5
#define LUAJIT_ARCH_ppc		5
#define LUAJIT_ARCH_MIPS	6
#define LUAJIT_ARCH_mips	6
#define LUAJIT_ARCH_MIPS32	6
#define LUAJIT_ARCH_mips32	6
#define LUAJIT_ARCH_MIPS64	7
#define LUAJIT_ARCH_mips64	7

/* Target OS. */
#define LUAJIT_OS_OTHER		0
#define LUAJIT_OS_WINDOWS	1
#define LUAJIT_OS_LINUX		2
#define LUAJIT_OS_OSX		3
#define LUAJIT_OS_BSD		4
#define LUAJIT_OS_POSIX		5

/* Number mode. */
#define LJ_NUMMODE_SINGLE	0	/* Single-number mode only. */
#define LJ_NUMMODE_SINGLE_DUAL	1	/* Default to single-number mode. */
#define LJ_NUMMODE_DUAL		2	/* Dual-number mode only. */
#define LJ_NUMMODE_DUAL_SINGLE	3	/* Default to dual-number mode. */

/* -- Target detection ---------------------------------------------------- */

/* Select native target if no target defined. */
#ifndef LUAJIT_TARGET

#if defined(__i386) || defined(__i386__) || defined(_M_IX86)
#define LUAJIT_TARGET	LUAJIT_ARCH_X86
#elif defined(__x86_64__) || defined(__x86_64) || defined(_M_X64) || defined(_M_AMD64)
#define LUAJIT_TARGET	LUAJIT_ARCH_X64
#elif defined(__arm__) || defined(__arm) || defined(__ARM__) || defined(__ARM)
#define LUAJIT_TARGET	LUAJIT_ARCH_ARM
#elif defined(__aarch64__) || defined(_M_ARM64)
#define LUAJIT_TARGET	LUAJIT_ARCH_ARM64
#elif defined(__ppc__) || defined(__ppc) || defined(__PPC__) || defined(__PPC) || defined(__powerpc__) || defined(__powerpc) || defined(__POWERPC__) || defined(__POWERPC) || defined(_M_PPC)
#define LUAJIT_TARGET	LUAJIT_ARCH_PPC
#elif defined(__mips64__) || defined(__mips64) || defined(__MIPS64__) || defined(__MIPS64)
#define LUAJIT_TARGET	LUAJIT_ARCH_MIPS64
#elif defined(__mips__) || defined(__mips) || defined(__MIPS__) || defined(__MIPS)
#define LUAJIT_TARGET	LUAJIT_ARCH_MIPS32
#else
#error "Architecture not supported (in this version), see: https://luajit.org/status.html#architectures"
#endif

#endif

/* Select native OS if no target OS defined. */
#ifndef LUAJIT_OS

#if defined(_WIN32) && !defined(_XBOX_VER)
#define LUAJIT_OS	LUAJIT_OS_WINDOWS
#elif defined(__linux__)
#define LUAJIT_OS	LUAJIT_OS_LINUX
#elif defined(__MACH__) && defined(__APPLE__)
#include "TargetConditionals.h"
#define LUAJIT_OS	LUAJIT_OS_OSX
#elif (defined(__FreeBSD__) || defined(__FreeBSD_kernel__) || \
       defined(__NetBSD__) || defined(__OpenBSD__) || \
       defined(__DragonFly__)) && !defined(__ORBIS__) && !defined(__PROSPERO__)
#define LUAJIT_OS	LUAJIT_OS_BSD
#elif (defined(__sun__) && defined(__svr4__))
#define LJ_TARGET_SOLARIS	1
#define LUAJIT_OS	LUAJIT_OS_POSIX
#elif defined(__HAIKU__)
#define LUAJIT_OS	LUAJIT_OS_POSIX
#elif defined(__CYGWIN__)
#define LJ_TARGET_CYGWIN	1
#define LUAJIT_OS	LUAJIT_OS_POSIX
#elif defined(__QNX__)
#define LJ_TARGET_QNX		1
#define LUAJIT_OS	LUAJIT_OS_POSIX
#elif defined(__GNU__)
#define LJ_TARGET_HURD		1
#define LUAJIT_OS	LUAJIT_OS_POSIX
#else
#define LUAJIT_OS	LUAJIT_OS_OTHER
#endif

#endif

/* Set target OS properties. */
#if LUAJIT_OS == LUAJIT_OS_WINDOWS
#define LJ_OS_NAME	"Windows"
#elif LUAJIT_OS == LUAJIT_OS_LINUX
#define LJ_OS_NAME	"Linux"
#elif LUAJIT_OS == LUAJIT_OS_OSX
#define LJ_OS_NAME	"OSX"
#elif LUAJIT_OS == LUAJIT_OS_BSD
#define LJ_OS_NAME	"BSD"
#elif LUAJIT_OS == LUAJIT_OS_POSIX
#define LJ_OS_NAME	"POSIX"
#else
#define LJ_OS_NAME	"Other"
#endif

#define LJ_TARGET_WINDOWS	(LUAJIT_OS == LUAJIT_OS_WINDOWS)
#define LJ_TARGET_LINUX		(LUAJIT_OS == LUAJIT_OS_LINUX)
#define LJ_TARGET_OSX		(LUAJIT_OS == LUAJIT_OS_OSX)
#define LJ_TARGET_BSD		(LUAJIT_OS == LUAJIT_OS_BSD)
#define LJ_TARGET_POSIX		(LUAJIT_OS > LUAJIT_OS_WINDOWS)
#define LJ_TARGET_DLOPEN	LJ_TARGET_POSIX

#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || LUAJIT_TARGET_IPHONE
#define LJ_TARGET_IOS		1
#else
#define LJ_TARGET_IOS		0
#endif

#ifdef __CELLOS_LV2__
#define LJ_TARGET_PS3		1
#define LJ_TARGET_CONSOLE	1
#endif

#ifdef __ORBIS__
#define LJ_TARGET_PS4		1
#define LJ_TARGET_CONSOLE	1
#undef NULL
#define NULL ((void*)0)
#endif

#ifdef __PROSPERO__
#define LJ_TARGET_PS5		1
#define LJ_TARGET_CONSOLE	1
#undef NULL
#define NULL ((void*)0)
#endif

#ifdef __psp2__
#define LJ_TARGET_PSVITA	1
#define LJ_TARGET_CONSOLE	1
#endif

#if _XBOX_VER >= 200
#define LJ_TARGET_XBOX360	1
#define LJ_TARGET_CONSOLE	1
#endif

#ifdef _DURANGO
#define LJ_TARGET_XBOXONE	1
#define LJ_TARGET_CONSOLE	1
#define LJ_TARGET_GC64		1
#endif

#ifdef __NX__
#define LJ_TARGET_NX		1
#define LJ_TARGET_CONSOLE	1
#undef NULL
#define NULL ((void*)0)
#endif

#ifdef _UWP
#define LJ_TARGET_UWP		1
#if LUAJIT_TARGET == LUAJIT_ARCH_X64
#define LJ_TARGET_GC64		1
#endif
#endif

/* -- Arch-specific settings ---------------------------------------------- */

/* Set target architecture properties. */
#if LUAJIT_TARGET == LUAJIT_ARCH_X86

#define LJ_ARCH_NAME		"x86"
#define LJ_ARCH_BITS		32
#define LJ_ARCH_ENDIAN		LUAJIT_LE
#define LJ_TARGET_X86		1
#define LJ_TARGET_X86ORX64	1
#define LJ_TARGET_EHRETREG	0
#define LJ_TARGET_EHRAREG	8
#define LJ_TARGET_MASKSHIFT	1
#define LJ_TARGET_MASKROT	1
#define LJ_TARGET_UNALIGNED	1
#define LJ_ARCH_NUMMODE		LJ_NUMMODE_SINGLE_DUAL

#elif LUAJIT_TARGET == LUAJIT_ARCH_X64

#define LJ_ARCH_NAME		"x64"
#define LJ_ARCH_BITS		64
#define LJ_ARCH_ENDIAN		LUAJIT_LE
#define LJ_TARGET_X64		1
#define LJ_TARGET_X86ORX64	1
#define LJ_TARGET_EHRETREG	0
#define LJ_TARGET_EHRAREG	16
#define LJ_TARGET_JUMPRANGE	31	/* +-2^31 = +-2GB */
#define LJ_TARGET_MASKSHIFT	1
#define LJ_TARGET_MASKROT	1
#define LJ_TARGET_UNALIGNED	1
#define LJ_ARCH_NUMMODE		LJ_NUMMODE_SINGLE_DUAL
#ifndef LUAJIT_DISABLE_GC64
#define LJ_TARGET_GC64		1
#elif LJ_TARGET_OSX
#error "macOS requires GC64 -- don't disable it"
#endif

#if !defined(LJ_ABI_BRANCH_TRACK) && (__CET__ & 1) && \
    LJ_TARGET_GC64 && defined(LUAJIT_ENABLE_CET_BR)
/*
** Control-Flow Enforcement Technique (CET) indirect branch tracking (IBT).
** This is not enabled by default because it causes a notable slowdown of
** the interpreter on all x64 CPUs, whether they have CET enabled or not.
** If your toolchain enables -fcf-protection=branch by default, you need
** to build with: make amalg XCFLAGS=-DLUAJIT_ENABLE_CET_BR
*/
#define LJ_ABI_BRANCH_TRACK	1
#endif

#if !defined(LJ_ABI_SHADOW_STACK) && (__CET__ & 2)
/*
** Control-Flow Enforcement Technique (CET) shadow stack (CET-SS).
** It has no code overhead and doesn't cause any slowdowns when unused.
** It can also be unconditionally enabled since all code already follows
** a strict CALL to RET correspondence for performance reasons (all modern
** CPUs use a (non-enforcing) shadow stack for return branch prediction).
*/
#define LJ_ABI_SHADOW_STACK	1
#endif

#elif LUAJIT_TARGET == LUAJIT_ARCH_ARM

#define LJ_ARCH_NAME		"arm"
#define LJ_ARCH_BITS		32
#define LJ_ARCH_ENDIAN		LUAJIT_LE
#if !defined(LJ_ARCH_HASFPU) && __SOFTFP__
#define LJ_ARCH_HASFPU		0
#endif
#if !defined(LJ_ABI_SOFTFP) && !__ARM_PCS_VFP
#define LJ_ABI_SOFTFP		1
#endif
#define LJ_ABI_EABI		1
#define LJ_TARGET_ARM		1
#define LJ_TARGET_EHRETREG	0
#define LJ_TARGET_EHRAREG	14
#define LJ_TARGET_JUMPRANGE	25	/* +-2^25 = +-32MB */
#define LJ_TARGET_MASKSHIFT	0
#define LJ_TARGET_MASKROT	1
#define LJ_TARGET_UNIFYROT	2	/* Want only IR_BROR. */
#define LJ_ARCH_NUMMODE		LJ_NUMMODE_DUAL

#if __ARM_ARCH >= 8 || __ARM_ARCH_8__ || __ARM_ARCH_8A__
#define LJ_ARCH_VERSION		80
#elif __ARM_ARCH == 7 || __ARM_ARCH_7__ || __ARM_ARCH_7A__ || __ARM_ARCH_7R__ || __ARM_ARCH_7S__ || __ARM_ARCH_7VE__
#define LJ_ARCH_VERSION		70
#elif __ARM_ARCH_6T2__
#define LJ_ARCH_VERSION		61
#elif __ARM_ARCH == 6 || __ARM_ARCH_6__ || __ARM_ARCH_6J__ || __ARM_ARCH_6K__ || __ARM_ARCH_6Z__ || __ARM_ARCH_6ZK__
#define LJ_ARCH_VERSION		60
#else
#define LJ_ARCH_VERSION		50
#endif

#elif LUAJIT_TARGET == LUAJIT_ARCH_ARM64

#define LJ_ARCH_BITS		64
#if defined(__AARCH64EB__)
#define LJ_ARCH_NAME		"arm64be"
#define LJ_ARCH_ENDIAN		LUAJIT_BE
#else
#define LJ_ARCH_NAME		"arm64"
#define LJ_ARCH_ENDIAN		LUAJIT_LE
#endif
#if !defined(LJ_ABI_PAUTH) && defined(__arm64e__)
#define LJ_ABI_PAUTH		1
#endif
#if !defined(LJ_ABI_BRANCH_TRACK) && (__ARM_FEATURE_BTI_DEFAULT & 1) && \
    defined(LUAJIT_ENABLE_CET_BR)
/* See comments about LUAJIT_ENABLE_CET_BR above. */
#define LJ_ABI_BRANCH_TRACK	1
#endif
#define LJ_TARGET_ARM64		1
#define LJ_TARGET_EHRETREG	0
#define LJ_TARGET_EHRAREG	30
#define LJ_TARGET_JUMPRANGE	27	/* +-2^27 = +-128MB */
#define LJ_TARGET_MASKSHIFT	1
#define LJ_TARGET_MASKROT	1
#define LJ_TARGET_UNIFYROT	2	/* Want only IR_BROR. */
#define LJ_TARGET_GC64		1
#define LJ_PAGESIZE		16384
#define LJ_ARCH_NUMMODE		LJ_NUMMODE_DUAL

#if __ARM_FEATURE_UNALIGNED
#define LJ_TARGET_UNALIGNED	1
#endif

#define LJ_ARCH_VERSION		80

#elif LUAJIT_TARGET == LUAJIT_ARCH_PPC

#ifndef LJ_ARCH_ENDIAN
#if __BYTE_ORDER__ != __ORDER_BIG_ENDIAN__
#define LJ_ARCH_ENDIAN		LUAJIT_LE
#else
#define LJ_ARCH_ENDIAN		LUAJIT_BE
#endif
#endif

#if _LP64
#define LJ_ARCH_BITS		64
#if LJ_ARCH_ENDIAN == LUAJIT_LE
#define LJ_ARCH_NAME		"ppc64le"
#else
#define LJ_ARCH_NAME		"ppc64"
#endif
#else
#define LJ_ARCH_BITS		32
#define LJ_ARCH_NAME		"ppc"

#if !defined(LJ_ARCH_HASFPU)
#if defined(_SOFT_FLOAT) || defined(_SOFT_DOUBLE)
#define LJ_ARCH_HASFPU		0
#else
#define LJ_ARCH_HASFPU		1
#endif
#endif

#if !defined(LJ_ABI_SOFTFP)
#if defined(_SOFT_FLOAT) || defined(_SOFT_DOUBLE)
#define LJ_ABI_SOFTFP		1
#else
#define LJ_ABI_SOFTFP		0
#endif
#endif
#endif

#if LJ_ABI_SOFTFP
#define LJ_ARCH_NUMMODE		LJ_NUMMODE_DUAL
#else
#define LJ_ARCH_NUMMODE		LJ_NUMMODE_DUAL_SINGLE
#endif

#define LJ_TARGET_PPC		1
#define LJ_TARGET_EHRETREG	3
#define LJ_TARGET_EHRAREG	65
#define LJ_TARGET_JUMPRANGE	25	/* +-2^25 = +-32MB */
#define LJ_TARGET_MASKSHIFT	0
#define LJ_TARGET_MASKROT	1
#define LJ_TARGET_UNIFYROT	1	/* Want only IR_BROL. */

#if LJ_TARGET_CONSOLE
#define LJ_ARCH_PPC32ON64	1
#define LJ_ARCH_NOFFI		1
#elif LJ_ARCH_BITS == 64
#error "No support for PPC64"
#undef LJ_TARGET_PPC
#endif

#if _ARCH_PWR7
#define LJ_ARCH_VERSION		70
#elif _ARCH_PWR6
#define LJ_ARCH_VERSION		60
#elif _ARCH_PWR5X
#define LJ_ARCH_VERSION		51
#elif _ARCH_PWR5
#define LJ_ARCH_VERSION		50
#elif _ARCH_PWR4
#define LJ_ARCH_VERSION		40
#else
#define LJ_ARCH_VERSION		0
#endif
#if _ARCH_PPCSQ
#define LJ_ARCH_SQRT		1
#endif
#if _ARCH_PWR5X
#define LJ_ARCH_ROUND		1
#endif
#if __PPU__
#define LJ_ARCH_CELL		1
#endif
#if LJ_TARGET_XBOX360
#define LJ_ARCH_XENON		1
#endif

#elif LUAJIT_TARGET == LUAJIT_ARCH_MIPS32 || LUAJIT_TARGET == LUAJIT_ARCH_MIPS64

#if defined(__MIPSEL__) || defined(__MIPSEL) || defined(_MIPSEL)
#if __mips_isa_rev >= 6
#define LJ_TARGET_MIPSR6	1
#define LJ_TARGET_UNALIGNED	1
#endif
#if LUAJIT_TARGET == LUAJIT_ARCH_MIPS32
#if LJ_TARGET_MIPSR6
#define LJ_ARCH_NAME		"mips32r6el"
#else
#define LJ_ARCH_NAME		"mipsel"
#endif
#else
#if LJ_TARGET_MIPSR6
#define LJ_ARCH_NAME		"mips64r6el"
#else
#define LJ_ARCH_NAME		"mips64el"
#endif
#endif
#define LJ_ARCH_ENDIAN		LUAJIT_LE
#else
#if LUAJIT_TARGET == LUAJIT_ARCH_MIPS32
#if LJ_TARGET_MIPSR6
#define LJ_ARCH_NAME		"mips32r6"
#else
#define LJ_ARCH_NAME		"mips"
#endif
#else
#if LJ_TARGET_MIPSR6
#define LJ_ARCH_NAME		"mips64r6"
#else
#define LJ_ARCH_NAME		"mips64"
#endif
#endif
#define LJ_ARCH_ENDIAN		LUAJIT_BE
#endif

#if !defined(LJ_ARCH_HASFPU)
#ifdef __mips_soft_float
#define LJ_ARCH_HASFPU		0
#else
#define LJ_ARCH_HASFPU		1
#endif
#endif

#if !defined(LJ_ABI_SOFTFP)
#ifdef __mips_soft_float
#define LJ_ABI_SOFTFP		1
#else
#define LJ_ABI_SOFTFP		0
#endif
#endif

#if LUAJIT_TARGET == LUAJIT_ARCH_MIPS32
#define LJ_ARCH_BITS		32
#define LJ_TARGET_MIPS32	1
#else
#define LJ_ARCH_BITS		64
#define LJ_TARGET_MIPS64	1
#define LJ_TARGET_GC64		1
#endif
#define LJ_TARGET_MIPS		1
#define LJ_TARGET_EHRETREG	4
#define LJ_TARGET_EHRAREG	31
#define LJ_TARGET_JUMPRANGE	28	/* 2^28 = 256MB-aligned region */
#define LJ_TARGET_MASKSHIFT	1
#define LJ_TARGET_MASKROT	1
#define LJ_TARGET_UNIFYROT	2	/* Want only IR_BROR. */
#define LJ_ARCH_NUMMODE		LJ_NUMMODE_DUAL

#if LJ_TARGET_MIPSR6
#define LJ_ARCH_VERSION		60
#elif _MIPS_ARCH_MIPS32R2 || _MIPS_ARCH_MIPS64R2
#define LJ_ARCH_VERSION		20
#else
#define LJ_ARCH_VERSION		10
#endif

#else
#error "No target architecture defined"
#endif

/* -- Checks for requirements --------------------------------------------- */

/* Check for minimum required compiler versions. */
#if defined(__GNUC__)
#if LJ_TARGET_X86
#if (__GNUC__ < 3) || ((__GNUC__ == 3) && __GNUC_MINOR__ < 4)
#error "Need at least GCC 3.4 or newer"
#endif
#elif LJ_TARGET_X64
#if __GNUC__ < 4
#error "Need at least GCC 4.0 or newer"
#endif
#elif LJ_TARGET_ARM
#if (__GNUC__ < 4) || ((__GNUC__ == 4) && __GNUC_MINOR__ < 2)
#error "Need at least GCC 4.2 or newer"
#endif
#elif LJ_TARGET_ARM64
#if __clang__
#if ((__clang_major__ < 3) || ((__clang_major__ == 3) && __clang_minor__ < 5)) && !defined(__NX_TOOLCHAIN_MAJOR__)
#error "Need at least Clang 3.5 or newer"
#endif
#else
#if (__GNUC__ < 4) || ((__GNUC__ == 4) && __GNUC_MINOR__ < 8)
#error "Need at least GCC 4.8 or newer"
#endif
#endif
#elif !LJ_TARGET_PS3
#if __clang__
#if ((__clang_major__ < 3) || ((__clang_major__ == 3) && __clang_minor__ < 5))
#error "Need at least Clang 3.5 or newer"
#endif
#else
#if (__GNUC__ < 4) || ((__GNUC__ == 4) && __GNUC_MINOR__ < 3)
#error "Need at least GCC 4.3 or newer"
#endif
#endif
#endif
#endif

/* Check target-specific constraints. */
#ifndef _BUILDVM_H
#if LJ_TARGET_X64
#if __USING_SJLJ_EXCEPTIONS__
#error "Need a C compiler with native exception handling on x64"
#endif
#elif LJ_TARGET_ARM
#if defined(__ARMEB__)
#error "No support for big-endian ARM"
#undef LJ_TARGET_ARM
#endif
#if __ARM_ARCH_6M__ || __ARM_ARCH_7M__ || __ARM_ARCH_7EM__
#error "No support for Cortex-M CPUs"
#undef LJ_TARGET_ARM
#endif
#if !(__ARM_EABI__ || LJ_TARGET_IOS)
#error "Only ARM EABI or iOS 3.0+ ABI is supported"
#undef LJ_TARGET_ARM
#endif
#elif LJ_TARGET_ARM64
#if defined(_ILP32)
#error "No support for ILP32 model on ARM64"
#undef LJ_TARGET_ARM64
#endif
#elif LJ_TARGET_PPC
#if defined(_LITTLE_ENDIAN) && (!defined(_BYTE_ORDER) || (_BYTE_ORDER == _LITTLE_ENDIAN))
#error "No support for little-endian PPC32"
#undef LJ_TARGET_PPC
#endif
#if defined(__NO_FPRS__) && !defined(_SOFT_FLOAT)
#error "No support for PPC/e500, use LuaJIT 2.0"
#undef LJ_TARGET_PPC
#endif
#elif LJ_TARGET_MIPS32
#if !((defined(_MIPS_SIM_ABI32) && _MIPS_SIM == _MIPS_SIM_ABI32) || (defined(_ABIO32) && _MIPS_SIM == _ABIO32))
#error "Only o32 ABI supported for MIPS32"
#undef LJ_TARGET_MIPS
#endif
#if LJ_TARGET_MIPSR6
/* Not that useful, since most available r6 CPUs are 64 bit. */
#error "No support for MIPS32R6"
#undef LJ_TARGET_MIPS
#endif
#elif LJ_TARGET_MIPS64
#if !((defined(_MIPS_SIM_ABI64) && _MIPS_SIM == _MIPS_SIM_ABI64) || (defined(_ABI64) && _MIPS_SIM == _ABI64))
/* MIPS32ON64 aka n32 ABI support might be desirable, but difficult. */
#error "Only n64 ABI supported for MIPS64"
#undef LJ_TARGET_MIPS
#endif
#endif
#endif

/* -- Derived defines ----------------------------------------------------- */

/* Enable or disable the dual-number mode for the VM. */
#if (LJ_ARCH_NUMMODE == LJ_NUMMODE_SINGLE && LUAJIT_NUMMODE == 2) || \
    (LJ_ARCH_NUMMODE == LJ_NUMMODE_DUAL && LUAJIT_NUMMODE == 1)
#error "No support for this number mode on this architecture"
#endif
#if LJ_ARCH_NUMMODE == LJ_NUMMODE_DUAL || \
    (LJ_ARCH_NUMMODE == LJ_NUMMODE_DUAL_SINGLE && LUAJIT_NUMMODE != 1) || \
    (LJ_ARCH_NUMMODE == LJ_NUMMODE_SINGLE_DUAL && LUAJIT_NUMMODE == 2)
#define LJ_DUALNUM		1
#else
#define LJ_DUALNUM		0
#endif

#if LJ_TARGET_IOS || LJ_TARGET_CONSOLE
/* Runtime code generation is restricted on iOS. Complain to Apple, not me. */
/* Ditto for the consoles. Complain to Sony or MS, not me. */
#ifndef LUAJIT_ENABLE_JIT
#define LJ_OS_NOJIT		1
#endif
#endif

/* 64 bit GC references. */
#if LJ_TARGET_GC64
#define LJ_GC64			1
#else
#define LJ_GC64			0
#endif

/* GC object allocator and next-gen GC gates are defined after LJ_64
** (which they depend on); see below.
*/

/* 2-slot frame info. */
#if LJ_GC64
#define LJ_FR2			1
#else
#define LJ_FR2			0
#endif

/* Disable or enable the JIT compiler. */
#if defined(LUAJIT_DISABLE_JIT) || defined(LJ_ARCH_NOJIT) || defined(LJ_OS_NOJIT)
#define LJ_HASJIT		0
#else
#define LJ_HASJIT		1
#endif

/* Windows ETW JIT symbol provider. Off by default: define LUAJIT_ENABLE_ETW
** (CMake: -DLUAJIT_ENABLE_ETW=ON) to compile it in.
*/
#if LJ_TARGET_WINDOWS && LJ_HASJIT && defined(LUAJIT_ENABLE_ETW)
#define LJ_HASETW		1
#else
#define LJ_HASETW		0
#endif

/* Disable or enable the FFI extension. */
#if defined(LUAJIT_DISABLE_FFI) || defined(LJ_ARCH_NOFFI)
#define LJ_HASFFI		0
#else
#define LJ_HASFFI		1
#endif

/* Disable or enable the string buffer extension. */
#if defined(LUAJIT_DISABLE_BUFFER)
#define LJ_HASBUFFER		0
#else
#define LJ_HASBUFFER		1
#endif

#if defined(LUAJIT_DISABLE_PROFILE)
#define LJ_HASPROFILE		0
#elif LJ_TARGET_POSIX
#define LJ_HASPROFILE		1
#define LJ_PROFILE_SIGPROF	1
#elif LJ_TARGET_PS3
#define LJ_HASPROFILE		1
#define LJ_PROFILE_PTHREAD	1
#elif LJ_TARGET_WINDOWS || LJ_TARGET_XBOX360
#define LJ_HASPROFILE		1
#define LJ_PROFILE_WTHREAD	1
#else
#define LJ_HASPROFILE		0
#endif

#ifndef LJ_ARCH_HASFPU
#define LJ_ARCH_HASFPU		1
#endif
#ifndef LJ_ABI_SOFTFP
#define LJ_ABI_SOFTFP		0
#endif
#define LJ_SOFTFP		(!LJ_ARCH_HASFPU)
#define LJ_SOFTFP32		(LJ_SOFTFP && LJ_32)

#ifndef LJ_ABI_PAUTH
#define LJ_ABI_PAUTH		0
#endif

#if LJ_ARCH_ENDIAN == LUAJIT_BE
#define LJ_LE			0
#define LJ_BE			1
#define LJ_ENDIAN_SELECT(le, be)	be
#define LJ_ENDIAN_LOHI(lo, hi)		hi lo
#else
#define LJ_LE			1
#define LJ_BE			0
#define LJ_ENDIAN_SELECT(le, be)	le
#define LJ_ENDIAN_LOHI(lo, hi)		lo hi
#endif

#if LJ_ARCH_BITS == 32
#define LJ_32			1
#define LJ_64			0
#else
#define LJ_32			0
#define LJ_64			1
#endif

/* Arena-based allocator for GC objects (depends on LJ_64/LJ_GC64).
** Arena GC is x64-only: the write barrier and color bits are touched in the
** x64 interpreter (vm_x64.dasc) and JIT backend (lj_asm_x86.h), and the arena
** allocator and the bitmap mark/sweep collector are a single unit -- there is
** no "arena allocator + classic tri-color GC" configuration. Hence
** LJ_HASGCARENA and LJ_HASGCMARK are kept equivalent (see below).
*/
/* T3b-2 strategy (b): GCARENA is x64-only. Fail loudly if enabled elsewhere. */
#if defined(LUAJIT_ENABLE_GCARENA) && !LJ_TARGET_X64
#error "LUAJIT_ENABLE_GCARENA is only supported on x64"
#endif

#if defined(LUAJIT_ENABLE_GCARENA) && !defined(LUAJIT_USE_SYSMALLOC) && \
    LJ_TARGET_X64
#if LJ_64 && !LJ_GC64
#define LJ_HASGCARENA		0	/* Needs full-width GC refs on 64 bit. */
#else
#define LJ_HASGCARENA		1
#endif
#else
#define LJ_HASGCARENA		0
#endif

/*
** Arena-based quad-color incremental GC (mark/sweep on the arena bitmap).
** x64 only and inseparable from the arena allocator: wherever arenas exist the
** mark collector runs, so this is always equal to LJ_HASGCARENA. Non-x64
** targets have neither arenas nor the mark collector -- they run the classic
** tri-color linked-list GC (lj_gc_classic.c).
*/
#if LJ_HASGCARENA
#define LJ_HASGCMARK		1
#else
#define LJ_HASGCMARK		0
#endif

/* Sweep tables on 17 independent chains in the classic collector. */
#ifndef LJ_OPT_TABLE_SWEEP
#define LJ_OPT_TABLE_SWEEP 0
#endif
#if LJ_OPT_TABLE_SWEEP && LJ_HASGCARENA
#error "LJ_OPT_TABLE_SWEEP requires classic GC (disable LUAJIT_ENABLE_GCARENA)"
#endif

/* Open-addressing string intern table is inseparable from arena GC.
** Arena NonTrav string free uses bitmap sweep + lj_strtab_remove; the classic
** chain intern + GCSsweepstring path is not the arena design. Force the two
** together: arena builds always get OPENADDR; non-arena never keeps it.
*/
#if LJ_HASGCARENA
#undef LUAJIT_STRTAB_OPENADDR
#define LUAJIT_STRTAB_OPENADDR	1
#else
#undef LUAJIT_STRTAB_OPENADDR
#endif

/* Colocate small hash parts (two nodes up to LJ_OPT_HASH_COLO_MAX nodes)
** with the table header. */
#ifndef LJ_OPT_HASH_COLO
#define LJ_OPT_HASH_COLO 0
#endif
/* Largest hash part (in nodes) colocated by LJ_OPT_HASH_COLO: 4, 8 or 16. */
#ifndef LJ_OPT_HASH_COLO_MAX
#define LJ_OPT_HASH_COLO_MAX 4
#endif
#if LJ_OPT_HASH_COLO_MAX != 4 && LJ_OPT_HASH_COLO_MAX != 8 && LJ_OPT_HASH_COLO_MAX != 16
#error "LJ_OPT_HASH_COLO_MAX must be 4, 8 or 16"
#endif
#if LJ_OPT_HASH_COLO && LJ_HASGCARENA
#error "LJ_OPT_HASH_COLO requires classic GC (disable LUAJIT_ENABLE_GCARENA)"
#endif
#if LJ_OPT_HASH_COLO && !LJ_GC64
#error "LJ_OPT_HASH_COLO needs GC64 table padding"
#endif

/* 0=strict (mt must already have __gc); 1=5.1 compat + late-bound __gc backfill.
** Default 1: LuaJIT is 5.1-based (newproxy; mt.__gc after setmetatable). */
#ifndef LUAJIT_ENABLE_FIN_UDATA_COMPAT
#define LUAJIT_ENABLE_FIN_UDATA_COMPAT	1
#endif

#ifndef LJ_TARGET_UNALIGNED
#define LJ_TARGET_UNALIGNED	0
#endif

#ifndef LJ_PAGESIZE
#define LJ_PAGESIZE		4096
#endif

/* Various workarounds for embedded operating systems or weak C runtimes. */
#if defined(__ANDROID__) || defined(__symbian__) || LJ_TARGET_XBOX360 || LJ_TARGET_WINDOWS
#define LUAJIT_NO_LOG2
#endif
#if LJ_TARGET_CONSOLE || (LJ_TARGET_IOS && __IPHONE_OS_VERSION_MIN_REQUIRED >= __IPHONE_8_0)
#define LJ_NO_SYSTEM		1
#endif

#if LJ_TARGET_WINDOWS || LJ_TARGET_CYGWIN
#define LJ_ABI_WIN		1
#else
#define LJ_ABI_WIN		0
#endif

#if LJ_TARGET_WINDOWS
#if LJ_TARGET_UWP
#define LJ_WIN_VALLOC	VirtualAllocFromApp
#define LJ_WIN_VPROTECT	VirtualProtectFromApp
extern void *LJ_WIN_LOADLIBA(const char *path);
#else
#define LJ_WIN_VALLOC	VirtualAlloc
#define LJ_WIN_VPROTECT	VirtualProtect
#define LJ_WIN_LOADLIBA(path)	LoadLibraryExA((path), NULL, 0)
#endif
#endif

#if defined(LUAJIT_NO_UNWIND) || __GNU_COMPACT_EH__ || defined(__symbian__) || LJ_TARGET_IOS || LJ_TARGET_PS3 || LJ_TARGET_PS4 || LJ_TARGET_PS5
#define LJ_NO_UNWIND		1
#endif

#if !LJ_NO_UNWIND && !defined(LUAJIT_UNWIND_INTERNAL) && (LJ_ABI_WIN || (defined(LUAJIT_UNWIND_EXTERNAL) && (defined(__GNUC__) || defined(__clang__))))
#define LJ_UNWIND_EXT		1
#else
#define LJ_UNWIND_EXT		0
#endif

#if LJ_UNWIND_EXT && LJ_HASJIT && !LJ_TARGET_ARM && !(LJ_ABI_WIN && LJ_TARGET_X86)
#define LJ_UNWIND_JIT		1
#else
#define LJ_UNWIND_JIT		0
#endif

/* Compatibility with Lua 5.1 vs. 5.2. */
#ifdef LUAJIT_ENABLE_LUA52COMPAT
#define LJ_52			1
#else
#define LJ_52			0
#endif

/* -- VM security --------------------------------------------------------- */

/* Don't make any changes here. Instead build with:
**   make "XCFLAGS=-DLUAJIT_SECURITY_flag=value"
**
** Important note to distro maintainers: DO NOT change the defaults for a
** regular distro build -- neither upwards, nor downwards!
** These build-time configurable security flags are intended for embedders
** who may have specific needs wrt. security vs. performance.
*/

/* Security defaults. */
#ifndef LUAJIT_SECURITY_PRNG
/* PRNG init: 0 = fixed/insecure, 1 = secure from OS. */
#define LUAJIT_SECURITY_PRNG	1
#endif

#ifndef LUAJIT_SECURITY_STRHASH
/* String hash: 0 = sparse only, 1 = sparse + dense. */
#define LUAJIT_SECURITY_STRHASH	1
#endif

#ifndef LUAJIT_SECURITY_STRID
/* String IDs: 0 = linear, 1 = reseed < 255, 2 = reseed < 15, 3 = random. */
#define LUAJIT_SECURITY_STRID	1
#endif

#ifndef LUAJIT_SECURITY_MCODE
/* Machine code page protection: 0 = insecure RWX, 1 = secure RW^X. */
#define LUAJIT_SECURITY_MCODE	1
#endif

#define LJ_SECURITY_MODE \
  ( 0u \
  | ((LUAJIT_SECURITY_PRNG & 3) << 0) \
  | ((LUAJIT_SECURITY_STRHASH & 3) << 2) \
  | ((LUAJIT_SECURITY_STRID & 3) << 4) \
  | ((LUAJIT_SECURITY_MCODE & 3) << 6) \
  )
#define LJ_SECURITY_MODESTRING \
  "\004prng\007strhash\005strid\005mcode"

#ifndef LUAJIT_DISABLE_DS
#define LJ_DS 1
#else 
#define LJ_DS 0
#endif

#ifndef LUAJIT_ENABLE_LUA51COMPAT
#define LUAJIT_ENABLE_LUA51COMPAT 1
#endif

// use LJ_DS_HOOKTABLE to simulator lua5.1 debug.sethook behavior */
#ifndef LJ_DS_HOOKTABLE
#define LJ_DS_HOOKTABLE LUAJIT_ENABLE_LUA51COMPAT
#endif

// disbale string.dump buildin lua function for lua5.1 behavior
#ifndef LJ_DS_STRING_DUMP_FIX
#define LJ_DS_STRING_DUMP_FIX LUAJIT_ENABLE_LUA51COMPAT
#endif

// fix math.mod to lua5.1 behavior
#ifndef LUA_COMPAT_MATH 
#define LUA_COMPAT_MATH LUAJIT_ENABLE_LUA51COMPAT
#endif

#ifndef LJ_DS_BIG_UPVAL_PATCH
#define LJ_DS_BIG_UPVAL_PATCH LUAJIT_ENABLE_LUA51COMPAT
#endif

#ifndef LJ_DS_PARSER_TABLE_PATCH
#define LJ_DS_PARSER_TABLE_PATCH LUAJIT_ENABLE_LUA51COMPAT
#endif

/* One-based array access and exact TSETM growth require vm_x64.dasc. */
#ifndef LUA_COMPAT_TABLE_ITERATION
#if LJ_TARGET_X64 && LJ_GC64
#define LUA_COMPAT_TABLE_ITERATION LUAJIT_ENABLE_LUA51COMPAT
#else
#define LUA_COMPAT_TABLE_ITERATION 0
#endif
#endif
#if LUA_COMPAT_TABLE_ITERATION && !(LJ_TARGET_X64 && LJ_GC64)
#error "LUA_COMPAT_TABLE_ITERATION requires x64 GC64"
#endif

/* GC timing can affect reinsert order. Keep this opt-in. */
#ifndef LUA_COMPAT_DEADKEY
#define LUA_COMPAT_DEADKEY 0
#endif

/* Interpreter-only long jumps for oversized source functions. */
#ifndef LJ_OPT_JMPX
#define LJ_OPT_JMPX 0
#endif
#if LJ_OPT_JMPX && !(LJ_TARGET_X64 && LJ_GC64)
#error "LJ_OPT_JMPX requires the x64 GC64 interpreter"
#endif

/* Keep the first operand on ties and unordered min/max comparisons. */
#ifndef LUA_COMPAT_MINMAX
#define LUA_COMPAT_MINMAX (LJ_TARGET_X86ORX64 && LUAJIT_ENABLE_LUA51COMPAT)
#endif
#if LUA_COMPAT_MINMAX && !LJ_TARGET_X86ORX64
#error "LUA_COMPAT_MINMAX is only supported on x86/x64"
#endif

/* Use the native table.remove and its trace recorder in DS builds. */
#ifndef LJ_OPT_TABLE_REMOVE
#if LJ_DS && !LJ_52
#define LJ_OPT_TABLE_REMOVE 1
#else
#define LJ_OPT_TABLE_REMOVE 0
#endif
#endif
#if LJ_OPT_TABLE_REMOVE && LJ_52
#error "LJ_OPT_TABLE_REMOVE is incompatible with LUAJIT_ENABLE_LUA52COMPAT"
#endif

#ifndef LUA_COMPAT_SETN
#define LUA_COMPAT_SETN LUAJIT_ENABLE_LUA51COMPAT
#endif

/* ASCII case conversion and fused buffer writes. */
#ifndef LJ_OPT_STRING_CASE
#define LJ_OPT_STRING_CASE LJ_DS
#endif

#ifndef LUA_COMPAT_GFIND
#define LUA_COMPAT_GFIND LUAJIT_ENABLE_LUA51COMPAT
#endif

#ifndef LUA_COMPAT_VARARG
#define LUA_COMPAT_VARARG LUAJIT_ENABLE_LUA51COMPAT
#endif

/* PUC 5.1 implicit arg semantics. The fused prologue uses vm_x64. */
#ifndef LUA_COMPAT_ARG51
#define LUA_COMPAT_ARG51 (LJ_DS && LUA_COMPAT_VARARG && LJ_TARGET_X64 && LJ_FR2)
#endif
#if LUA_COMPAT_ARG51 && !(LUA_COMPAT_VARARG && LJ_TARGET_X64 && LJ_FR2)
#error "LUA_COMPAT_ARG51 requires LUA_COMPAT_VARARG and x64 GC64"
#endif

/* Legacy select-based arg.n is only used when LUA_COMPAT_ARG51 is off. */
#ifndef LUA_COMPAT_VARARG_N
#define LUA_COMPAT_VARARG_N 0
#endif

#ifndef LUA_COMPAT_LEX_UNICODE
#define LUA_COMPAT_LEX_UNICODE !LUAJIT_ENABLE_LUA51COMPAT
#endif

/* Lua 5.1 tolerates an unknown escape: the backslash is dropped and the
** character is kept ("\q" -> "q", "\x41" -> "x41"), and an out-of-range
** decimal escape is reported as "escape sequence too large".  LuaJIT and
** Lua 5.2 reject unknown escapes ("invalid escape sequence") and keep that
** wording for the decimal overflow.  Gated separately from
** LUA_COMPAT_LEX_UNICODE, so a stock-LuaJIT build keeps stock behaviour. */
#ifndef LUA_COMPAT_LEX_XESC
#define LUA_COMPAT_LEX_XESC LUAJIT_ENABLE_LUA51COMPAT
#endif

/* Lua 5.1 treats %g and %G as literals in string patterns. */
#ifndef LUA_COMPAT_PATTERN_G
#define LUA_COMPAT_PATTERN_G (LUAJIT_ENABLE_LUA51COMPAT && !LJ_52)
#endif

#ifndef LUA_COMPAT_STRFMT
#define LUA_COMPAT_STRFMT LUAJIT_ENABLE_LUA51COMPAT
#endif

/* Specialized suffix searches and single-byte substitutions. */
#ifndef LJ_OPT_STRING_PATTERNS
#define LJ_OPT_STRING_PATTERNS LJ_DS
#endif

#ifndef LJ_UNPACK_PATCH
#define LJ_UNPACK_PATCH LUAJIT_ENABLE_LUA51COMPAT
#endif

#ifndef LJ_DS_STR_HASH_PATCH
#define LJ_DS_STR_HASH_PATCH LUAJIT_ENABLE_LUA51COMPAT
#endif

#ifndef LJ_NO_SYSTEM
#define LJ_NO_SYSTEM 0
#endif

#if LJ_DS_BIG_UPVAL_PATCH
#undef LJ_MAX_UPVAL
#define LJ_MAX_UPVAL	160
#endif

#if LJ_DS
/* With LJ_DS_STR_HASH_PATCH the string ID is the Lua 5.1 hash, so string ID
** randomization does not apply. The intern table keeps its collision
** fallback (LUAJIT_SECURITY_STRHASH, upstream default): lj_str_alloc
** recomputes the 5.1 sid for strings in secondary-hash chains.
*/
#undef LUAJIT_SECURITY_STRID
#define LUAJIT_SECURITY_STRID 0
#endif

#ifndef LJ_DS_LOADBUFFER_PATCH
#define LJ_DS_LOADBUFFER_PATCH LJ_DS
#endif

#ifndef LJ_DS_IO_FOPEN_PATCH
#define LJ_DS_IO_FOPEN_PATCH LJ_DS
#endif

#ifndef LJ_DS_DEBUG_GETINFO_PATCH
#define LJ_DS_DEBUG_GETINFO_PATCH LJ_DS
#endif

#ifndef LJ_DS_FULL_GC_HOOK
#define LJ_DS_FULL_GC_HOOK LJ_DS
#endif

#ifndef LJ_DS_PATCH_READLINE
#define LJ_DS_PATCH_READLINE 0
#endif

/* LJ_DS_LOADLOG: dump loaded chunk bodies (env DS_LOADLOG=1, optional
** DS_LOADLOG_FILTER=<substr>) into <game>/data/ds_loaddump/. */
#ifndef LJ_DS_LOADLOG
#define LJ_DS_LOADLOG 0
#endif

/* Engine-parity debug.traceback/luaL_traceback text: the db_errorfb shape of
** the win/mac/linux engine-embedded Lua ("LUA ERROR stack traceback:" header,
** "\n" + 8 spaces indent, "%s" short_src + "(line,1)", and no "<%s:%d>"
** fallback for nameless frames).
** Default: on with LJ_DS; override -DLJ_DS_TRACEBACK_PATCH=0 for stock LuaJIT
** formatting. */
#ifndef LJ_DS_TRACEBACK_PATCH
#define LJ_DS_TRACEBACK_PATCH	LJ_DS
#endif

/* Engine-parity frame naming for debug.getinfo/traceback.  The engine-embedded
** Lua 5.1 getfuncname() (macOS _db_errorfb path: ldebug.c:544-555) names only
** frames pushed by OP_CALL/OP_TAILCALL/OP_TFORLOOP; a frame entered through a
** metamethod (VM-called __index/__newindex/...) keeps namewhat == "" and the
** engine prints no " in function '...'" suffix.  LuaJIT's lj_debug_funcname()
** reports "metamethod" + the metamethod event name for exactly those frames, so
** the printed traceback (and the name fields mods read via debug.getinfo) would
** otherwise differ from the engine's Lua.  Suppressing it restores parity.
** Default: on with LJ_DS_TRACEBACK_PATCH; override
** -DLJ_DS_DEBUG_FUNCNAME_PATCH=0 for stock LuaJIT naming. */
#ifndef LJ_DS_DEBUG_FUNCNAME_PATCH
#define LJ_DS_DEBUG_FUNCNAME_PATCH LJ_DS_TRACEBACK_PATCH
#endif

/* DST/Klei compat API (declarations in lua.h, implementations in lj_api.c):
** process-wide execution-error sink and protected-call status override.
** Mirrors the Android client's LuaJIT (lua_setexecutionerror @0x00c324bc,
** lua_pcall override @0x00c3e510); the client exports no lua_settimeslice.
** Default: on with LJ_DS; override -DLJ_DS_EXECERROR=0 -DLJ_DS_PCALL_ERRSTATUS=0
** to drop the entry points entirely.
** LJ_DS_PCALL_ERRSTATUS additionally requires LJ_DS_EXECERROR. */
#ifndef LJ_DS_EXECERROR
#define LJ_DS_EXECERROR		LJ_DS
#endif

#ifndef LJ_DS_PCALL_ERRSTATUS
#define LJ_DS_PCALL_ERRSTATUS	LJ_DS
#endif

/* Engine-loaded chunkname marker for the item-server call-stack guard.
** The game's file loaders register the raw path in a proto field that plain
** Lua code cannot forge (loadstring only changes proto->chunkname), so a
** forged frame can be told apart from a genuinely loaded file.
** Entry points (declared in lua.h when enabled, implemented in lj_api.c):
**   lua_setfuncchunkname(L, idx, name)   -> game loaders only
**   lua_getfuncchunkname(L, idx)     -> NULL when the frame is untrusted
** Stores a GCRef, so gc_traverse_proto marks it and string.dump never
** serializes it (reloaded bytecode is untrusted by construction).
** Default: on with LJ_DS; override -DLJ_DS_CHUNKNAME_MARKER=0 to drop the
** field and both entry points entirely (restores the upstream GCproto
** layout/behaviour). */
#ifndef LJ_DS_CHUNKNAME_MARKER
#define LJ_DS_CHUNKNAME_MARKER	LJ_DS
#endif

/* Real PUC Lua 5.1 string.dump for mods.
**
** Every successful text compile keeps its exact source bytes (one GCstr per
** compile, shared by the whole prototype tree) plus a pre-order prototype index,
** so the host can ask an out-of-process PUC 5.1 state for genuine Lua 5.1
** bytecode for one function. The host publishes the dump entry point through the
** lj_ds_puc_dump data slot (declared in lj_obj.h, defined in lib_string.c);
** with no host attached nothing is captured and the conversion refuses the dump
** instead of leaking native LuaJIT bytes.
**
** The reader capture and the data slot disappear with -DLJ_DS_PUC51_DUMP=0.
** GCproto.dssource is compiled out too and shrinks the struct, so buildvm and
** every target TU must see the same layout-affecting definitions: CMake feeds
** the effective directory definitions to the layout probe and to buildvm, and
** the Makefile forwards the -D subset of TARGET_CFLAGS to HOST_ACFLAGS
** (XCFLAGS already reaches both). */
#ifndef LJ_DS_PUC51_DUMP
#define LJ_DS_PUC51_DUMP	LJ_DS
#endif

/* The dump service derives every request from GCproto.firstline, and
** LUAJIT_DISABLE_DEBUGINFO forces every prototype's firstline to 0, so a build
** with the dump feature cannot answer string.dump with engine-identical
** bytecode. Refuse the combination instead of failing the shape check at run
** time. */
#if (LJ_DS || LJ_DS_PUC51_DUMP) && defined(LUAJIT_DISABLE_DEBUGINFO) && LUAJIT_DISABLE_DEBUGINFO
#error "LJ_DS builds require debug info (do not define LUAJIT_DISABLE_DEBUGINFO)"
#endif

/* PUC 5.1 f_parser probes the first byte with luaZ_lookahead(); when that probe
** hits EOF, luaY_parser/luaX_setinput calls luaZ_fill() again.  LuaJIT's
** lj_lex_setup() reads once and treats EOF as an empty chunk, so a stateful
** load(reader) sees one call where PUC 5.1 sees two.  Retry once on the initial
** EOF so the reader call count matches PUC 5.1.
** Override with -DLJ_DS_PUC51_LOAD_EOF_RETRY=0 for stock LuaJIT behaviour. */
#ifndef LJ_DS_PUC51_LOAD_EOF_RETRY
#define LJ_DS_PUC51_LOAD_EOF_RETRY	LJ_DS
#endif

/* Bytecode policy: compile-time reject every chunk starting with \x1b, i.e.
** PUC and LuaJIT bytecode.  Default LJ_DS (the game VM).  An outer C API may
** switch one state to native LuaJIT bytecode semantics
** (lua_ds_allow_lj_bytecode: lifts this reject and keeps string.dump native),
** which is how the CLI, tools and private injector states work; PUC 5.1
** bytecode stays rejected by LJ_DS_PUC51_DUMP either way.
** Builds that never want the reject code pass -DLJ_DS_REJECT_BINARY_CHUNKS=0. */
#ifndef LJ_DS_REJECT_BINARY_CHUNKS
#define LJ_DS_REJECT_BINARY_CHUNKS	LJ_DS
#endif

#if LJ_DS
#undef LUAJIT_ENABLE_FIN_UDATA_COMPAT
#define LUAJIT_ENABLE_FIN_UDATA_COMPAT	1
#endif

/* Match Don't Starve Together game lua_State sizeof/offsets (linux x64).
** Game hardcodes L+0xB8/0xC0/0xC1 (reserved/userdata/flag). Mainthread L
** sits immediately before global_State in GG_State; without pad those stores
** clobber g->gc.ssbtop. Off by default when LJ_DS=0 or non-x64.
** Override: -DLJ_DS_LUA_STATE_LAYOUT=0/1 */
#ifndef LJ_DS_LUA_STATE_LAYOUT
#if LJ_DS && LJ_TARGET_X64
#define LJ_DS_LUA_STATE_LAYOUT	1
#else
#define LJ_DS_LUA_STATE_LAYOUT	0
#endif
#endif

#if LJ_DS_LUA_STATE_LAYOUT
#define LJ_DST_LUA_STATE_SIZE		200	/* 0xc8 */
#define LJ_DST_LUA_STATE_RESERVED	184	/* 0xb8 */
#define LJ_DST_LUA_STATE_USERDATA	192	/* 0xc0 */
#endif

/* Tail-call compatibility is interpreter-only. Compiled code does not keep
** virtual tail counts or provide Lua 5.1 tail-frame/debug-hook semantics.
** Disable JIT for the functions whose call chains need these guarantees.
** Also a DynASM define for vm_x64.dasc; the build systems read it back from
** this header (Makefile: -dM text), so keep the value a literal 1 or 0. */
#ifndef LUA_COMPAT_TAILCALL_COUNT
#if LJ_TARGET_X64 && LUAJIT_ENABLE_LUA51COMPAT
#define LUA_COMPAT_TAILCALL_COUNT 1
#else
#define LUA_COMPAT_TAILCALL_COUNT 0
#endif
#endif

#ifndef LUA_COMPAT_TAILCALL_DEBUG
#define LUA_COMPAT_TAILCALL_DEBUG LUA_COMPAT_TAILCALL_COUNT
#endif

/* 5.1 PCRC parity: a tail call to a C/fast function must not elide the caller
** frame.  5.1's OP_TAILCALL only replaces the frame for Lua callees (PCRLUA);
** for C callees it calls them normally and keeps the caller frame
** (src/lua51/src/lvm.c:611-636).  With this switch on, BC_CALLT tests the
** caller's JIT mode: when the engine is off, the caller has PROTO_NOJIT, or
** this build has no JIT, C/FF callees run as a normal call. The trailing
** BC_RETM (emitted by the parser) returns their results. JIT-eligible callers
** use native frame replacement even during warmup, preserving C stitching
** and direct fast-function recording. Lua callees always replace the frame.
** Implemented by the x64+GC64 interpreter backend only (vm_x64.dasc, LJ_FR2);
** all other backends (x86, x64 without GC64, arm, ...) keep stock semantics and
** never emit the trailing BC_RETM. The JIT does not record retained C frames.
** Default: on with LJ_DS.  Override -DLUA_COMPAT_TAILCALL_CFRAME=0 for stock
** LuaJIT behavior (caller frame elided, C frame unnamed). */
#ifndef LUA_COMPAT_TAILCALL_CFRAME
#if LJ_DS && LJ_TARGET_X64 && LJ_FR2
#define LUA_COMPAT_TAILCALL_CFRAME 1
#else
#define LUA_COMPAT_TAILCALL_CFRAME 0
#endif
#endif

/* PUC 5.1 call-frame limit parity: PUC overflows on the call frame count
** (LUAI_MAXCALLS), not on the value stack size.  x64 compat builds keep
** shadow frame state in the tailcalls array's leading slots. */
#ifndef LUA_COMPAT_FRAMELIMIT
#if LUA_COMPAT_TAILCALL_COUNT && LJ_TARGET_X64 && LJ_FR2
#define LUA_COMPAT_FRAMELIMIT 1
#else
#define LUA_COMPAT_FRAMELIMIT 0
#endif
#endif
#if LUA_COMPAT_FRAMELIMIT
#if !(LUA_COMPAT_TAILCALL_COUNT && LJ_TARGET_X64 && LJ_FR2)
#error "LUA_COMPAT_FRAMELIMIT requires x64 GC64 and LUA_COMPAT_TAILCALL_COUNT"
#endif
/* PUC grows CallInfo geometrically. The base record occupies one slot.
** After the first overflow restore_stack_limit trims to LUAI_MAXCALLS. */
#define LJ_FRAME_FIRST 16383
#define LJ_FRAME_MAX 19999
#define LJ_FRAME_CMAX 200  /* LUAI_MAXCCALLS in PUC 5.1. */
/* tailcalls[-3] C entry bound, [-2] CallInfo capacity, [-1] depth bound. */
#define LJ_FRAME_META 3
#undef LUAI_MAXSTACK
#define LUAI_MAXSTACK 4500000
#else
#define LJ_FRAME_META 0
#endif

#ifndef LUA_COMPAT_DEBUG_TRACE_C_DISABLE_ADDRESS
#define LUA_COMPAT_DEBUG_TRACE_C_DISABLE_ADDRESS LUAJIT_ENABLE_LUA51COMPAT
#endif


#ifndef LJ_DS_ENABLE_GC_STEP_TIME
#define LJ_DS_ENABLE_GC_STEP_TIME LJ_DS
#define LUA_GCSTEPTIME 10
#define LUA_GCSTEP2 11
#endif

#define LJ_DS_DISABLE_GC_STEP LJ_DS_ENABLE_GC_STEP_TIME

#ifndef LJ_DS_CUSTOM_OS_DATE
#define LJ_DS_CUSTOM_OS_DATE LJ_DS
#endif

#ifndef LUA_COMPAT_DISABLE_FUNCTION_BUILTIN_INFO
#define LUA_COMPAT_DISABLE_FUNCTION_BUILTIN_INFO LUAJIT_ENABLE_LUA51COMPAT
#endif

#ifndef LUA_COMPAT_BUILTIN_FUNCTION_INFO_TO_C
#define LUA_COMPAT_BUILTIN_FUNCTION_INFO_TO_C LUAJIT_ENABLE_LUA51COMPAT
#endif

#endif
