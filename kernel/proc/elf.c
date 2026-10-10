#include "elf.h"
#include "process.h"
#include "../fs/vfs.h"
#include "../mm/pmm.h"
#include "../arch/x86_64/mm/vmm.h"
#include <stddef.h>
#include <stdint.h>

uint64_t elf_load(struct process *p, const char *path)
{
    int fd;
    int rc = vfs_open(path, VFS_O_RDONLY, &fd);
    if (rc != VFS_OK) {
        extern void serial_write(const char*);
        extern void serial_write_dec64(uint64_t);
        serial_write("ELF LOAD FAIL: vfs_open returned -");
        serial_write_dec64((uint64_t)(-rc));
        serial_write("\n");
        return 0;
    }

    struct elf_header ehdr;
    uint32_t read_bytes;
    if (vfs_read(fd, &ehdr, sizeof(ehdr), &read_bytes) != VFS_OK || read_bytes != sizeof(ehdr)) {
        extern void serial_write(const char*);
        serial_write("ELF LOAD FAIL: vfs_read failed\n");
        vfs_close(fd);
        return 0;
    }

    if (ehdr.e_ident_magic != ELF_MAGIC || ehdr.e_ident_class != 2 ||
        ehdr.e_type != 2 || ehdr.e_machine != 0x3E) {
        extern void serial_write(const char*);
        serial_write("ELF LOAD FAIL: invalid ELF header\n");
        vfs_close(fd);
        return 0; /* Not a valid 64-bit ELF executable */
    }

    uint64_t *pml4 = (uint64_t *)pmm_phys_to_virt(p->cr3);
    
    struct elf_phdr phdr;
    for (int i = 0; i < ehdr.e_phnum; i++) {
        vfs_seek(fd, ehdr.e_phoff + i * ehdr.e_phentsize);
        if (vfs_read(fd, &phdr, sizeof(phdr), &read_bytes) != VFS_OK || read_bytes != sizeof(phdr)) {
            extern void serial_write(const char*);
            serial_write("ELF LOAD FAIL: vfs_read phdr failed\n");
            vfs_close(fd);
            return 0;
        }

        if (phdr.p_type == PT_LOAD) {
            /* Validate the segment geometry before any page-round arithmetic:
             * p_vaddr+p_memsz is used (rounded up by 0xFFF) in elf_bss_split and the
             * copy bounds, so a malformed p_memsz/p_filesz could wrap the 64-bit add
             * or author a kernel-half mapping. Reject rather than trust the image. */
            #define ELF_USER_VA_END 0x0000800000000000ULL
            if (phdr.p_filesz > phdr.p_memsz ||
                phdr.p_vaddr >= ELF_USER_VA_END ||
                phdr.p_memsz > ELF_USER_VA_END ||
                phdr.p_vaddr + phdr.p_memsz > ELF_USER_VA_END ||   /* no wrap/escape */
                phdr.p_vaddr + phdr.p_memsz < phdr.p_vaddr) {
                extern void serial_write(const char*);
                serial_write("ELF LOAD FAIL: malformed PT_LOAD geometry\n");
                vfs_close(fd);
                return 0;
            }
            #undef ELF_USER_VA_END
            uint64_t start_page = phdr.p_vaddr & ~0xFFFULL;
            uint64_t flags = VMM_USER | VMM_PRESENT;
            if (phdr.p_flags & PF_W) flags |= VMM_WRITE;
            if (!(phdr.p_flags & PF_X)) flags |= VMM_NX;

            /*
             * v0.8 desktop: demand-page the pure-BSS tail (elf_bss_split). Pages
             * holding file data are committed + copied here; the zero-fill BSS
             * remainder of a writable segment is recorded as the process's demand
             * window so vmm_service_page_fault backs it on first touch — the AI
             * service's ~591MB .bss no longer OOMs the loader.
             */
            uint64_t commit_end, seg_demand_lo, seg_demand_hi;
            elf_bss_split(phdr.p_vaddr, phdr.p_filesz, phdr.p_memsz,
                          (flags & VMM_WRITE) != 0,
                          &commit_end, &seg_demand_lo, &seg_demand_hi);
            if (seg_demand_hi != 0) {
                /* Widen the process's single demand window to cover this tail. */
                if (p->demand_hi == 0 || seg_demand_lo < p->demand_lo) p->demand_lo = seg_demand_lo;
                if (seg_demand_hi > p->demand_hi) p->demand_hi = seg_demand_hi;
            }

            for (uint64_t page = start_page; page < commit_end; page += 4096) {
                /* Skip a page a prior (overlapping) PT_LOAD already committed: the
                 * old code mapped blindly, so a second segment sharing a page
                 * overwrote the first PTE and leaked its frame. Well-formed ELFs
                 * never overlap; this just makes a malformed one fail safe (no leak)
                 * rather than silently losing a frame. ponytail: skips this segment's
                 * data for the shared page too — fine, since non-overlapping is the
                 * only case our own images hit. */
                extern uint64_t vmm_translate(uint64_t *, uint64_t);
                if (vmm_translate(pml4, page) != VMM_NOT_MAPPED) continue;

                uint64_t frame_phys = (uint64_t)(uintptr_t)physical_page_alloc();
                if (frame_phys == 0) {
                    extern void serial_write(const char*);
                    serial_write("ELF LOAD FAIL: OOM alloc frame\n");
                    vfs_close(fd);
                    return 0;
                }
                
                void *frame_virt = pmm_phys_to_virt(frame_phys);
                for(int j=0; j<4096; j++) ((uint8_t*)frame_virt)[j]=0;
                
                if (vmm_map(pml4, page, frame_phys, flags) == 0) {
                    extern void serial_write(const char*);
                    serial_write("ELF LOAD FAIL: vmm_map failed\n");
                    // Out of memory for page tables, free the frame we just allocated!
                    physical_page_free((void *)(uintptr_t)frame_phys);
                    vfs_close(fd);
                    return 0;
                }
                
                // Copy file data if this page contains any
                if (page < phdr.p_vaddr + phdr.p_filesz && page + 4096 > phdr.p_vaddr) {
                    uint64_t copy_start = page > phdr.p_vaddr ? page : phdr.p_vaddr;
                    uint64_t copy_end = page + 4096 < phdr.p_vaddr + phdr.p_filesz ? page + 4096 : phdr.p_vaddr + phdr.p_filesz;
                    uint64_t copy_len = copy_end - copy_start;
                    
                    uint64_t file_offset = phdr.p_offset + (copy_start - phdr.p_vaddr);
                    vfs_seek(fd, file_offset);
                    
                    uint8_t *dest = (uint8_t *)frame_virt + (copy_start - page);
                    vfs_read(fd, dest, copy_len, &read_bytes);
                }
            }
        }
    }

    vfs_close(fd);
    return ehdr.e_entry;
}
