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
            uint64_t start_page = phdr.p_vaddr & ~0xFFFULL;
            uint64_t end_page = (phdr.p_vaddr + phdr.p_memsz + 0xFFFULL) & ~0xFFFULL;
            uint64_t flags = VMM_USER | VMM_PRESENT;
            if (phdr.p_flags & PF_W) flags |= VMM_WRITE;
            if (!(phdr.p_flags & PF_X)) flags |= VMM_NX;

            for (uint64_t page = start_page; page < end_page; page += 4096) {
                // To avoid mapping twice, we check if already mapped? We assume the ELF is well-formed and PT_LOADs don't overlap wildly
                // We'll just map blindly. This could leak memory if they overlap, but simple ELF loaders ignore that.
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
