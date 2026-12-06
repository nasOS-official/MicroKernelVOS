// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef __ELF_H
#define __ELF_H

#include "tasks.h"
#include <stdint.h>

#define PT_LOAD 0x00000001
#define PF_X 0x1
#define PF_W 0x2
#define PF_R 0x4


#define ELFCLASS64   2
#define ELFDATA2LSB  1
#define EV_CURRENT   1
#define ET_EXEC      2
#define ET_DYN       3
#define PT_NULL      0
#define PT_INTERP    3
#define EM_X86_64    62
#define EM_AARCH64   183
#define EM_RISCV     243

#if defined(__riscv)
#  define ELF_TARGET_MACHINE EM_RISCV
#elif defined(__x86_64__)
#  define ELF_TARGET_MACHINE EM_X86_64
#elif defined(__aarch64__)
#  define ELF_TARGET_MACHINE EM_AARCH64
#else
#  error "unknown target architecture"
#endif

#define ELF_MAX_PHNUM 128
#define USER_VA_MIN  MMU_LOW_LEVEL_PAGE_SIZE 
#define USER_VA_MAX   MMU_USER_SPACE_END


typedef struct {
    uint8_t EI_MAG[4];
    uint8_t EI_CLASS;
    uint8_t EI_DATA;
    uint8_t EI_VERSION;
    uint8_t EI_OSABI;
    uint8_t EI_ABIVERSION;
    uint8_t EI_PAD[7];
} e_ident_t;

typedef struct {
    e_ident_t e_ident;
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} elf_format;


typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} p_header;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} s_header;

_Static_assert(sizeof(elf_format) == 64, "Elf64_Ehdr must be 64 bytes");
_Static_assert(sizeof(p_header)   == 56, "Elf64_Phdr must be 56 bytes");


void* loadelf(process_t* process, const uint8_t* addr, uint64_t lenght);

#endif