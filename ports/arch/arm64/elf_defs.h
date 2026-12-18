#pragma once

#define ELF_NATIVE_CLASS   ELFCLASS64
#define ELF_NATIVE_MACHINE EM_AARCH64

typedef Elf64_Ehdr ElfNative_Ehdr;
typedef Elf64_Phdr ElfNative_Phdr;
