#ifndef BUDDY_ELF_H
#define BUDDY_ELF_H

#include <stdint.h>
#include "process.h"

#define ELF_MAGIC 0x464C457FU /* 0x7F 'E' 'L' 'F' */

struct elf_header {
    uint32_t e_ident_magic;
    uint8_t  e_ident_class;   /* 2 = 64-bit */
    uint8_t  e_ident_data;    /* 1 = little endian */
    uint8_t  e_ident_version;
    uint8_t  e_ident_osabi;
    uint64_t e_ident_pad;
    
    uint16_t e_type;          /* 2 = EXEC */
    uint16_t e_machine;       /* 0x3E = x86_64 */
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
} __attribute__((packed));

struct elf_phdr {
    uint32_t p_type;   /* 1 = PT_LOAD */
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed));

#define PT_LOAD 1
#define PF_X 1
#define PF_W 2
#define PF_R 4

/*
 * Load an ELF executable from the filesystem into the specified process.
 * Temporarily switches to the process's CR3, reads the segments, maps them,
 * and returns the entry point (or 0 on failure).
 */
uint64_t elf_load(struct process *p, const char *path);

#endif
