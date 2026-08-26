# Buddy OS — v0.2 build
#
# Fails loudly if the cross-toolchain isn't present rather than silently
# falling back to a host compiler (ADR-0004).

CC      := x86_64-elf-gcc
AS      := nasm
LD      := x86_64-elf-gcc

BUILD_DIR   := build
LIMINE_DIR  := boot/limine/vendor
ISO_ROOT    := $(BUILD_DIR)/iso_root

# -mno-sse/-mno-sse2/-mno-mmx/-mno-80387: permanent, load-bearing —
# see ADR-0010. Without these, GCC's auto-vectorizer is free to emit
# SSE2 instructions for innocuous-looking code (it did, for pmm.c's
# bitmap-fill loop), and this kernel has never enabled SSE at the CPU
# level (CR0/CR4), so any such instruction faults. Do not remove these
# flags without also implementing real FPU/SSE context management,
# which is out of scope until a future milestone actually needs it.
CFLAGS  := -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
           -mno-red-zone -mcmodel=kernel -m64 \
           -mno-sse -mno-sse2 -mno-mmx -mno-80387 \
           -Wall -Wextra -std=gnu11 -O2 -g \
           -Ikernel/include

LDFLAGS := -nostdlib -nostartfiles -static -no-pie \
           -T kernel/arch/x86_64/linker.ld

C_SOURCES := kernel/core/kernel_main.c \
             kernel/drivers/vga_console.c \
             kernel/drivers/serial.c \
             kernel/drivers/rtc.c \
             kernel/drivers/keyboard.c \
             kernel/drivers/keyboard_decode.c \
             kernel/drivers/ata.c \
             kernel/drivers/pci.c \
             kernel/drivers/rtl8139.c \
             kernel/fs/fat.c \
             kernel/fs/vfs.c \
             kernel/mm/pmm.c \
             kernel/mm/memory.c \
             kernel/arch/x86_64/cpu/gdt.c \
             kernel/arch/x86_64/mm/vmm.c \
             kernel/arch/x86_64/mm/uaccess.c \
             kernel/arch/x86_64/cpu/idt.c \
             kernel/arch/x86_64/cpu/usermode.c \
             kernel/arch/x86_64/cpu/syscall.c \
             kernel/arch/x86_64/cpu/pic.c \
             kernel/arch/x86_64/cpu/timer.c \
             kernel/arch/x86_64/cpu/timer_preempt.c \
             kernel/proc/process.c \
             kernel/proc/thread.c \
             kernel/proc/scheduler.c \
             kernel/ipc/channel.c \
             kernel/ipc/ipc_selftest.c

ASM_SOURCES := kernel/arch/x86_64/boot/entry.asm \
               kernel/arch/x86_64/cpu/halt.asm \
               kernel/arch/x86_64/cpu/gdt_flush.asm \
               kernel/arch/x86_64/cpu/ring3_switch.asm \
               kernel/arch/x86_64/cpu/context_switch.asm \
               kernel/arch/x86_64/cpu/timer_isr.asm

C_OBJECTS   := $(patsubst %.c,$(BUILD_DIR)/%.o,$(C_SOURCES))
ASM_OBJECTS := $(patsubst %.asm,$(BUILD_DIR)/%.o,$(ASM_SOURCES))
OBJECTS     := $(C_OBJECTS) $(ASM_OBJECTS)

KERNEL_ELF := $(BUILD_DIR)/kernel.elf
ISO        := $(BUILD_DIR)/buddy-os.iso

.PHONY: all iso clean run run-debug check-toolchain test

all: check-toolchain $(KERNEL_ELF)

check-toolchain:
	@command -v $(CC) >/dev/null 2>&1 || { \
		echo "ERROR: $(CC) not found. Build the cross-toolchain per"; \
		echo "docs/development/development-environment.md before running make."; \
		exit 1; }
	@command -v $(AS) >/dev/null 2>&1 || { \
		echo "ERROR: nasm not found on PATH."; exit 1; }

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: %.asm
	@mkdir -p $(dir $@)
	$(AS) -f elf64 $< -o $@

$(KERNEL_ELF): $(OBJECTS) kernel/arch/x86_64/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJECTS)

iso: all
	@test -d $(LIMINE_DIR) || { \
		echo "ERROR: $(LIMINE_DIR) not found."; \
		echo "See boot/limine/README.md to vendor Limine v12.5.1 first."; \
		exit 1; }
	mkdir -p $(ISO_ROOT)/boot/limine
	mkdir -p $(ISO_ROOT)/EFI/BOOT
	cp $(KERNEL_ELF) $(ISO_ROOT)/boot/kernel.elf
	cp boot/limine/limine.conf $(ISO_ROOT)/boot/limine/limine.conf
	cp $(LIMINE_DIR)/limine-bios.sys $(ISO_ROOT)/boot/limine/
	cp $(LIMINE_DIR)/limine-bios-cd.bin $(ISO_ROOT)/boot/limine/
	cp $(LIMINE_DIR)/limine-uefi-cd.bin $(ISO_ROOT)/boot/limine/
	cp $(LIMINE_DIR)/BOOTX64.EFI $(ISO_ROOT)/EFI/BOOT/
	xorriso -as mkisofs -R -r -J \
		-b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		$(ISO_ROOT) -o $(ISO)
	$(LIMINE_DIR)/limine bios-install $(ISO)
	@echo "Built $(ISO)"

run: iso
	qemu-system-x86_64 -cdrom $(ISO) -serial stdio -no-reboot -no-shutdown -m 256M

run-debug: iso
	qemu-system-x86_64 -cdrom $(ISO) -serial stdio -no-reboot -no-shutdown -m 256M -s -S

# Host-native unit tests. Deliberately NOT part of `make all`/`make iso`
# — these compile with host gcc, not the x86_64-elf cross-compiler.
# Every file under test (pmm.c, process.c, thread.c, scheduler.c) has
# zero hardware dependency by design — see ADR-0008 and each file's
# header comment.
test:
	@mkdir -p $(BUILD_DIR)
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_pmm \
		tests/kernel/test_pmm.c kernel/mm/pmm.c
	$(BUILD_DIR)/test_pmm
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_scheduler \
		tests/kernel/test_scheduler.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c
	$(BUILD_DIR)/test_scheduler
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_thread_pmm \
		tests/kernel/test_thread_pmm.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c
	$(BUILD_DIR)/test_thread_pmm
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_context_switch_host \
		tests/kernel/test_context_switch_host.c \
		tests/kernel/context_switch_host_verify.S
	$(BUILD_DIR)/test_context_switch_host
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_scheduler_integration \
		tests/kernel/test_scheduler_integration.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c \
		kernel/mm/pmm.c
	$(BUILD_DIR)/test_scheduler_integration
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_preempt_frame \
		tests/kernel/test_preempt_frame.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c
	$(BUILD_DIR)/test_preempt_frame
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_timer_preempt \
		tests/kernel/test_timer_preempt.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c \
		kernel/proc/scheduler.c tests/kernel/context_switch_host_verify.S \
		kernel/arch/x86_64/cpu/timer_preempt.c
	$(BUILD_DIR)/test_timer_preempt
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_gdt \
		tests/kernel/test_gdt.c
	$(BUILD_DIR)/test_gdt
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_vmm \
		tests/kernel/test_vmm.c
	$(BUILD_DIR)/test_vmm
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_ipc \
		tests/kernel/test_ipc.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/ipc/channel.c kernel/proc/scheduler.c kernel/proc/thread.c \
		kernel/proc/process.c kernel/mm/pmm.c
	$(BUILD_DIR)/test_ipc
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_devices \
		tests/kernel/test_devices.c
	$(BUILD_DIR)/test_devices
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_keyboard \
		tests/kernel/test_keyboard.c kernel/drivers/keyboard_decode.c
	$(BUILD_DIR)/test_keyboard
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_ata \
		tests/kernel/test_ata.c
	$(BUILD_DIR)/test_ata
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_block \
		tests/kernel/test_block.c
	$(BUILD_DIR)/test_block
	@command -v mformat >/dev/null 2>&1 || { \
		echo "ERROR: mtools (mformat/mcopy) is required to author the FAT16"; \
		echo "host-test fixture. Install it (e.g. apt-get install mtools)."; \
		exit 1; }
	python3 tests/integration/make_fat_image.py $(BUILD_DIR)/fat16_fixture.img 16
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_fat \
		tests/kernel/test_fat.c
	$(BUILD_DIR)/test_fat $(BUILD_DIR)/fat16_fixture.img
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_fat_write \
		tests/kernel/test_fat_write.c
	$(BUILD_DIR)/test_fat_write $(BUILD_DIR)/fat16_fixture.img
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_vfs \
		tests/kernel/test_vfs.c
	$(BUILD_DIR)/test_vfs $(BUILD_DIR)/fat16_fixture.img
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_pci \
		tests/kernel/test_pci.c
	$(BUILD_DIR)/test_pci
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_rtl8139 \
		tests/kernel/test_rtl8139.c
	$(BUILD_DIR)/test_rtl8139
	gcc -Wall -Wextra -Ikernel/include -o $(BUILD_DIR)/test_net \
		tests/kernel/test_net.c
	$(BUILD_DIR)/test_net

clean:
	rm -rf $(BUILD_DIR)
