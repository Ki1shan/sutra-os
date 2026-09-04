# Buddy OS — v0.2 build
#
# Fails loudly if the cross-toolchain isn't present rather than silently
# falling back to a host compiler (ADR-0004).

CC      := gcc
AS      := nasm
LD      := gcc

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
             kernel/core/spinlock.c \
             kernel/drivers/vga_console.c \
             kernel/drivers/serial.c \
             kernel/drivers/rtc.c \
             kernel/drivers/keyboard.c \
             kernel/drivers/keyboard_decode.c \
             kernel/drivers/mouse.c \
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
             kernel/arch/x86_64/acpi/acpi.c \
             kernel/arch/x86_64/cpu/lapic.c \
             kernel/arch/x86_64/cpu/ioapic.c \
             kernel/arch/x86_64/cpu/smp.c \
             kernel/proc/process.c \
             kernel/proc/thread.c \
             kernel/proc/scheduler.c \
             kernel/proc/spawn.c \
             kernel/proc/elf.c \
             kernel/ipc/channel.c \
             kernel/ipc/ipc_selftest.c \
             kernel/security/capability.c

ASM_SOURCES := kernel/arch/x86_64/boot/entry.asm \
               kernel/arch/x86_64/cpu/halt.asm \
               kernel/arch/x86_64/cpu/gdt_flush.asm \
               kernel/arch/x86_64/cpu/ring3_switch.asm \
               kernel/arch/x86_64/cpu/context_switch.asm \
               kernel/arch/x86_64/cpu/timer_isr.asm \
               kernel/arch/x86_64/cpu/smp_trampoline.asm

C_OBJECTS   := $(patsubst %.c,$(BUILD_DIR)/%.o,$(C_SOURCES))
ASM_OBJECTS := $(patsubst %.asm,$(BUILD_DIR)/%.o,$(ASM_SOURCES))
OBJECTS     := $(C_OBJECTS) $(ASM_OBJECTS)

KERNEL_ELF := $(BUILD_DIR)/kernel.elf
ISO        := $(BUILD_DIR)/buddy-os.iso
DISK_IMG   := $(BUILD_DIR)/disk.img

# The userspace payloads that live on the FAT16 boot disk. INIT.ELF (the desktop
# compositor) is what the kernel spawns first; CHILD.ELF is spawned by processes
# via tool_exec; SUTRA.ELF is the headless audit driver used by the QEMU
# integration tests. See make_fat_image.py for how they are placed.
USER_ELVES := user/init.elf user/child.elf user/sutra_test.elf

# Extra flags appended to the QEMU command line for `run`/`run-debug`. Left empty
# so end users get KVM auto-acceleration and a graphical window by default; set it
# for constrained hosts, e.g.  make run QEMU_EXTRA='-accel tcg -display none'.
QEMU_EXTRA ?=

.PHONY: all iso clean run run-debug check-toolchain test fat user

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

USER_CFLAGS = -nostdlib -ffreestanding -O2 -Wall -Wextra -static -fno-pic -fno-pie -mno-red-zone -mcmodel=large -mno-sse -mno-sse2 -mno-mmx -msoft-float

user/init.elf: user/init.c bg_wallpaper.bgra.o
	$(CC) $(USER_CFLAGS) -o $@ $^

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

run: iso $(DISK_IMG)
	qemu-system-x86_64 -cdrom $(ISO) -boot d \
		-drive file=$(DISK_IMG),if=ide,index=0,format=raw \
		-serial stdio -no-reboot -no-shutdown -m 256M $(QEMU_EXTRA)

run-debug: iso $(DISK_IMG)
	qemu-system-x86_64 -cdrom $(ISO) -boot d \
		-drive file=$(DISK_IMG),if=ide,index=0,format=raw \
		-serial stdio -no-reboot -no-shutdown -m 256M -s -S $(QEMU_EXTRA)

# Host-native unit tests. Deliberately NOT part of `make all`/`make iso`
# — these compile with host gcc, not the x86_64-elf cross-compiler.
# Every file under test (pmm.c, process.c, thread.c, scheduler.c) has
# zero hardware dependency by design — see ADR-0008 and each file's
# header comment.
test:
	@mkdir -p $(BUILD_DIR)
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_pmm \
		tests/kernel/test_pmm.c kernel/mm/pmm.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_pmm
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_scheduler \
		tests/kernel/test_scheduler.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_scheduler
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_thread_pmm \
		tests/kernel/test_thread_pmm.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_thread_pmm
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_process_reap \
		tests/kernel/test_process_reap.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_process_reap
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_context_switch_host \
		tests/kernel/test_context_switch_host.c \
		tests/kernel/context_switch_host_verify.S
	$(BUILD_DIR)/test_context_switch_host
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_scheduler_integration \
		tests/kernel/test_scheduler_integration.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c \
		kernel/mm/pmm.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_scheduler_integration
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_preempt_frame \
		tests/kernel/test_preempt_frame.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_preempt_frame
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_timer_preempt \
		tests/kernel/test_timer_preempt.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c \
		kernel/proc/scheduler.c tests/kernel/context_switch_host_verify.S \
		kernel/arch/x86_64/cpu/timer_preempt.c
	$(BUILD_DIR)/test_timer_preempt
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_smp_sched \
		tests/kernel/test_smp_sched.c \
		kernel/ipc/channel.c kernel/proc/scheduler.c kernel/proc/thread.c \
		kernel/proc/process.c kernel/mm/pmm.c tests/kernel/mock_spinlock.c \
		tests/kernel/context_switch_host_verify.S
	$(BUILD_DIR)/test_smp_sched
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_gdt \
		tests/kernel/test_gdt.c
	$(BUILD_DIR)/test_gdt
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_vmm \
		tests/kernel/test_vmm.c
	$(BUILD_DIR)/test_vmm
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_ipc \
		tests/kernel/test_ipc.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/ipc/channel.c kernel/proc/scheduler.c kernel/proc/thread.c \
		kernel/proc/process.c kernel/mm/pmm.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_ipc
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_capability \
		tests/kernel/test_capability.c kernel/security/capability.c
	$(BUILD_DIR)/test_capability
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_devices \
		tests/kernel/test_devices.c
	$(BUILD_DIR)/test_devices
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_keyboard \
		tests/kernel/test_keyboard.c kernel/drivers/keyboard_decode.c
	$(BUILD_DIR)/test_keyboard
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_ata \
		tests/kernel/test_ata.c
	$(BUILD_DIR)/test_ata
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_block \
		tests/kernel/test_block.c
	$(BUILD_DIR)/test_block
	@command -v mformat >/dev/null 2>&1 || { \
		echo "ERROR: mtools (mformat/mcopy) is required to author the FAT16"; \
		echo "host-test fixture. Install it (e.g. apt-get install mtools)."; \
		exit 1; }
	python3 tests/integration/make_fat_image.py $(BUILD_DIR)/fat16_fixture.img 16
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_fat \
		tests/kernel/test_fat.c
	$(BUILD_DIR)/test_fat $(BUILD_DIR)/fat16_fixture.img
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_fat_write \
		tests/kernel/test_fat_write.c
	$(BUILD_DIR)/test_fat_write $(BUILD_DIR)/fat16_fixture.img
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_vfs \
		tests/kernel/test_vfs.c
	$(BUILD_DIR)/test_vfs $(BUILD_DIR)/fat16_fixture.img
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_pci \
		tests/kernel/test_pci.c
	$(BUILD_DIR)/test_pci
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_rtl8139 \
		tests/kernel/test_rtl8139.c
	$(BUILD_DIR)/test_rtl8139
	gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_net \
		tests/kernel/test_net.c
	$(BUILD_DIR)/test_net

clean:
	rm -rf $(BUILD_DIR)


# bg_wallpaper.bgra is a generated asset, not a committed blob: regenerate it
# deterministically so a clean checkout can build user/init.elf. 1280x720 BGRA.
bg_wallpaper.bgra: scripts/gen_wallpaper.py
	python3 scripts/gen_wallpaper.py $@ 1280 720

%.bgra.o: %.bgra
	objcopy -I binary -O elf64-x86-64 -B i386 $< $@


user/sutra_test.elf: user/sutra_test.c user/sutra.c
	$(CC) $(USER_CFLAGS) -o $@ user/sutra_test.c user/sutra.c

# Phase 6 observation/vision/context exit-criterion payload (see tests/integration/
# v0.8_observe_test.py). Used as INIT.ELF: runs SUTRA Vision on the REAL framebuffer
# and drains the REAL observation ring into the Context engine. Links user/sutra.c
# for the obs/vision/ctx/tool library, like sutra_test.elf.
user/sutra_observer.elf: user/sutra_observer.c user/sutra.c
	$(CC) $(USER_CFLAGS) -o $@ user/sutra_observer.c user/sutra.c

# child.elf — minimal ring-3 payload spawned by INIT via tool_exec("/CHILD.ELF").
# Freestanding _start (inline asm: sys_write "CHILD RUNNING" + sys_exit(42)); no
# wallpaper/libc dependency. A clean checkout must be able to rebuild this from
# source rather than relying on the committed binary (release-engineering rule).
user/child.elf: user/child.c
	$(CC) $(USER_CFLAGS) -o $@ $<

# Phase 3 IPC block/resume exit-criterion payloads (see tests/integration/
# v0.8_ipc_test.py). ipc_init.elf is used as INIT.ELF (the ring-3 sender) and
# ipc_recv.elf as CHILD.ELF (the ring-3 receiver that blocks on ipc_recv and
# resumes when the sender delivers). Freestanding, standalone, like child.elf.
user/ipc_recv.elf: user/ipc_recv.c
	$(CC) $(USER_CFLAGS) -o $@ $<

user/ipc_init.elf: user/ipc_init.c
	$(CC) $(USER_CFLAGS) -o $@ $<

# Phase 5 capability-enforcement exit-criterion payloads (see tests/integration/
# v0.8_cap_test.py). cap_init.elf is used as INIT.ELF (spawned with CAP_ALL) and
# cap_child.elf as CHILD.ELF (baseline caps: a HELD sys_write works, a MISSING
# sys_mmap_fb is denied -EPERM + audited). Freestanding, standalone, like child.elf.
user/cap_child.elf: user/cap_child.c
	$(CC) $(USER_CFLAGS) -o $@ $<

user/cap_init.elf: user/cap_init.c
	$(CC) $(USER_CFLAGS) -o $@ $<

# Aggregate: build every userspace payload.
user: $(USER_ELVES)

# The bootable FAT16 data disk the kernel mounts at runtime. make_fat_image.py
# authors a --scratch volume (SCRATCH.TAG write-authorization + KEEP.TXT) and
# copies in whichever user ELFs exist as INIT.ELF / SUTRA.ELF / CHILD.ELF. This
# is what makes `make run` boot into real userspace instead of being diskless.
$(DISK_IMG): $(USER_ELVES) tests/integration/make_fat_image.py
	@mkdir -p $(BUILD_DIR)
	@command -v mformat >/dev/null 2>&1 || { \
		echo "ERROR: mtools (mformat/mcopy) is required to author the boot disk."; \
		echo "Install it (e.g. apt-get install mtools)."; exit 1; }
	python3 tests/integration/make_fat_image.py $(DISK_IMG) 16 --scratch

fat: $(DISK_IMG)
