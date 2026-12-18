#pragma once

#define ELF_NATIVE_CLASS   ELFCLASS32
#define ELF_NATIVE_MACHINE EM_MIPS

typedef Elf32_Ehdr ElfNative_Ehdr;
typedef Elf32_Phdr ElfNative_Phdr;
