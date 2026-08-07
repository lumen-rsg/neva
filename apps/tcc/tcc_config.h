//
// tcc_config.h — Silt OS configuration for Tiny C Compiler
//
// This header is force-included before any TCC source file.
// It configures TCC for ARM64 static-only compilation on Silt OS.
//

#ifndef TCC_CONFIG_H
#define TCC_CONFIG_H

// --- Target Architecture ---
#define TCC_TARGET_ARM64 1

// --- Disable features we don't have/want ---
#define CONFIG_TCC_BACKTRACE 0
#define CONFIG_TCC_BCHECK 0
#define CONFIG_TCC_ASM 0        // ARM64 inline asm not implemented in upstream

// --- Static-only: no dynamic linking ---
#define CONFIG_TCC_STATIC 1
// NOTE: Do NOT define ELF_OBJ_ONLY — it would exclude elf_output_file
// which we need for static ELF output.

// --- Disable JIT/run mode ---
// Do NOT define TCC_IS_NATIVE — this disables tccrun.c entirely
// (auto-defined when __aarch64__ matches TCC_TARGET_ARM64 — we undef it after)
#ifdef TCC_IS_NATIVE
#undef TCC_IS_NATIVE
#endif

// --- Disable threading ---
#define CONFIG_TCC_SEMLOCK 0

// --- Single translation unit ---
#define ONE_SOURCE 1

// --- Silt OS paths ---
// {B} resolves to CONFIG_TCCDIR, which we set to "/" on Silt
// This gives us /include, /lib for headers and runtime files
#define CONFIG_TCCDIR "/"
#define CONFIG_TCC_SYSINCLUDEPATHS "{B}/include"
#define CONFIG_TCC_LIBPATHS "{B}/lib"
#define CONFIG_TCC_CRTPREFIX "{B}/lib"

// --- Default compiler switches ---
// -static: no dynamic linker on Silt OS, always produce static executables
#define CONFIG_TCC_SWITCHES "-static"

// --- Silt OS provides these via libsilt ---
// Tell TCC's source that these exist
#define HAVE_STDINT_H 1

// --- Suppress unused function warnings for TCC code ---
// TCC uses many functions conditionally; some are "unused" in our config
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-function-declaration"

#endif // TCC_CONFIG_H
