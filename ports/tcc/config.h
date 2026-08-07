//
// config.h — Silt OS configuration for TCC
//
// This replaces the auto-generated config.h from TCC's configure script.
//

#ifndef TCC_CONFIG_H_GUARD
#define TCC_CONFIG_GUARD

// Target: ARM64
#define TCC_TARGET_ARM64 1

// Static-only mode
#define CONFIG_TCC_STATIC 1

// Disable features we don't support
#define CONFIG_TCC_BACKTRACE 0
#define CONFIG_TCC_BCHECK 0
#define CONFIG_TCC_ASM 0
#define CONFIG_TCC_SEMLOCK 0

// ELF object-only (no dynamic linking)
// NOTE: Do NOT define ELF_OBJ_ONLY — it excludes elf_output_file which we need!
// #define ELF_OBJ_ONLY 1

// Disable native run mode
// (don't define TCC_IS_NATIVE)

// Single source build
#define ONE_SOURCE 1

// CRITICAL: Undefine TCC_IS_NATIVE — we don't want JIT/run mode
// (it's auto-defined when __aarch64__ && TCC_TARGET_ARM64 match)
#ifdef TCC_IS_NATIVE
#undef TCC_IS_NATIVE
#endif

// Package info
#define TCC_VERSION "0.9.28-silt"
#define CONFIG_TCCDIR "/"
#define TCC_LIBTCC1 "libtcc1.a"

#endif
