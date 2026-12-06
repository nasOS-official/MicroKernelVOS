// SPDX-License-Identifier: GPL-2.0-or-later
#include <stdint.h>
#include <string.h>
#include "debug.h"
#include "elf.h"
#include "mmu.h"
#include "paging.h"
#include "tasks.h"

static inline bool range_ok(uint64_t off, uint64_t size, uint64_t total) {
    return off <= total && size <= total - off;
}

void* loadelf(process_t* process, const uint8_t* addr, uint64_t lenght) {
    if (process == NULL || addr == NULL)        return NULL;
    if (process->mmu_top_table == 0)            return NULL;
    if (lenght < sizeof(elf_format))            return NULL;

    const elf_format* h = (const elf_format*)addr;

    if (h->e_ident.EI_MAG[0] != 0x7f || h->e_ident.EI_MAG[1] != 'E' ||
        h->e_ident.EI_MAG[2] != 'L'  || h->e_ident.EI_MAG[3] != 'F') return NULL;
    if (h->e_ident.EI_CLASS   != ELFCLASS64)    return NULL;
    if (h->e_ident.EI_DATA    != ELFDATA2LSB)   return NULL;
    if (h->e_ident.EI_VERSION != EV_CURRENT)    return NULL;
    if (h->e_version          != EV_CURRENT)    return NULL;

    if (h->e_type    != ET_EXEC)                return NULL;
    if (h->e_machine != ELF_TARGET_MACHINE)     return NULL;

    if (h->e_ehsize    < sizeof(elf_format))    return NULL;
    if (h->e_phentsize < sizeof(p_header))      return NULL;
    if (h->e_phnum == 0 || h->e_phnum > ELF_MAX_PHNUM) return NULL;
    if (h->e_phoff < sizeof(elf_format))        return NULL;
    if (!range_ok(h->e_phoff,
                  (uint64_t)h->e_phnum * h->e_phentsize, lenght)) return NULL;

    uint64_t entry = h->e_entry;
    bool entry_ok  = false;
    uint16_t loads = 0;

    for (uint16_t i = 0; i < h->e_phnum; i++) {
        const p_header* ph = (const p_header*)
            (addr + h->e_phoff + (uint64_t)i * h->e_phentsize);

        if (ph->p_type == PT_INTERP) return NULL;
        if (ph->p_type != PT_LOAD)   continue;
        loads++;

        if (ph->p_filesz > ph->p_memsz) return NULL;
        if (ph->p_memsz == 0)           continue;
        if (!range_ok(ph->p_offset, ph->p_filesz, lenght)) return NULL;

        if (ph->p_vaddr < USER_VA_MIN || ph->p_vaddr >= USER_VA_MAX) return NULL;
        if (ph->p_memsz > USER_VA_MAX - ph->p_vaddr)                 return NULL;

        if (ph->p_align > 1) {
            if (ph->p_align & (ph->p_align - 1)) return NULL;
            if (ph->p_align >= MMU_LOW_LEVEL_PAGE_SIZE &&
                ((ph->p_vaddr ^ ph->p_offset) & (ph->p_align - 1))) return NULL;
        }

        for (uint16_t j = 0; j < i; j++) {
            const p_header* q = (const p_header*)
                (addr + h->e_phoff + (uint64_t)j * h->e_phentsize);
            if (q->p_type != PT_LOAD || q->p_memsz == 0) continue;
            if (ph->p_vaddr < q->p_vaddr + q->p_memsz &&
                q->p_vaddr  < ph->p_vaddr + ph->p_memsz) return NULL;
        }

        if ((ph->p_flags & PF_X) &&
            entry >= ph->p_vaddr && entry < ph->p_vaddr + ph->p_memsz)
            entry_ok = true;
    }

    if (loads == 0 || !entry_ok) return NULL;

    uintptr_t saved = mmu_get_top_table();
    mmu_set_top_table(process->mmu_top_table);

    for (uint16_t i = 0; i < h->e_phnum; i++) {
        const p_header* ph = (const p_header*)
            (addr + h->e_phoff + (uint64_t)i * h->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;

		uint64_t start = ph->p_vaddr & ~MMU_LOW_LEVEL_PAGE_MASK;
		uint64_t end   = (ph->p_vaddr + ph->p_memsz + MMU_LOW_LEVEL_PAGE_MASK)
						& ~MMU_LOW_LEVEL_PAGE_MASK;
		uint64_t pages = (end - start) >> MMU_LOW_LEVEL_SHIFT;

        alloc_user_pages(process->mmu_top_table, ph->p_vaddr, pages, UNSAFE_FLAG);

        memset((void*)ph->p_vaddr, 0, ph->p_memsz);

        if (ph->p_filesz)
            memcpy((void*)ph->p_vaddr, addr + ph->p_offset, ph->p_filesz);
    }

    mmu_set_top_table(saved);
    return (void*)entry;
}