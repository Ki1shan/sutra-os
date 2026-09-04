TRAMPOLINE_BASE equ 0x8000

[BITS 16]
global smp_trampoline_start
global smp_trampoline_end
global smp_trampoline_data_cr3
global smp_trampoline_data_stack
global smp_trampoline_data_entry
global smp_trampoline_data_gs

smp_trampoline_start:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax

    lgdt [TRAMPOLINE_BASE + gdt32_desc - smp_trampoline_start]

    mov eax, cr0
    or al, 1
    mov cr0, eax

    jmp 0x08:(TRAMPOLINE_BASE + pm32 - smp_trampoline_start)

[BITS 32]
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    ; Enable PAE
    mov eax, cr4
    or eax, (1 << 5)
    mov cr4, eax

    ; Load CR3
    mov eax, [TRAMPOLINE_BASE + smp_trampoline_data_cr3 - smp_trampoline_start]
    mov cr3, eax

    ; Enable Long Mode in EFER
    mov ecx, 0xC0000080
    rdmsr
    or eax, ((1 << 8) | (1 << 11)) ; Enable LME and NXE
    wrmsr

    ; Enable Paging
    mov eax, cr0
    or eax, (1 << 31)
    mov cr0, eax

    ; Jump to 64-bit mode
    jmp 0x18:(TRAMPOLINE_BASE + lm64 - smp_trampoline_start)

[BITS 64]
lm64:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor ax, ax
    mov fs, ax
    mov gs, ax

    mov rbx, TRAMPOLINE_BASE

    ; Load Stack
    mov rsp, [rbx + smp_trampoline_data_stack - smp_trampoline_start]
    
    ; Load GS_BASE (MSR 0xC0000101)
    mov ecx, 0xC0000101
    mov eax, [rbx + smp_trampoline_data_gs - smp_trampoline_start]
    mov edx, [rbx + smp_trampoline_data_gs - smp_trampoline_start + 4]
    wrmsr

    ; Set Kernel GS BASE as well
    mov ecx, 0xC0000102
    wrmsr

    ; Call C entry
    mov rdi, [rbx + smp_trampoline_data_gs - smp_trampoline_start]
    mov rax, [rbx + smp_trampoline_data_entry - smp_trampoline_start]
    call rax

.hang:
    cli
    hlt
    jmp .hang

align 16
gdt32:
    dq 0 ; null
    ; 32-bit code (0x08)
    dw 0xFFFF, 0x0000
    db 0x00, 0x9A, 0xCF, 0x00
    ; 32-bit data (0x10)
    dw 0xFFFF, 0x0000
    db 0x00, 0x92, 0xCF, 0x00
    ; 64-bit code (0x18)
    dw 0xFFFF, 0x0000
    db 0x00, 0x9A, 0xAF, 0x00
    ; 64-bit data (0x20)
    dw 0xFFFF, 0x0000
    db 0x00, 0x92, 0xAF, 0x00

gdt32_desc:
    dw gdt32_desc - gdt32 - 1
    dd TRAMPOLINE_BASE + gdt32 - smp_trampoline_start

align 8
smp_trampoline_data_cr3: dq 0
smp_trampoline_data_stack: dq 0
smp_trampoline_data_entry: dq 0
smp_trampoline_data_gs: dq 0

smp_trampoline_end:
