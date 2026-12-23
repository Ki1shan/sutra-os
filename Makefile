# SUTRA OS build
#
# The target toolchain is deliberately separate from the host toolchain.
# `TARGET_TOOLCHAIN=host` is the supported Option B fallback for environments
# without x86_64-elf GCC; it is freestanding/64-bit, but it is not a true
# cross-compiler. Select `TARGET_TOOLCHAIN=cross` when x86_64-elf-* is
# installed. The build never selects the cross profile implicitly from PATH.
TARGET_TOOLCHAIN ?= host
TARGET_PREFIX    ?= x86_64-elf-
RELEASE ?= 0
SOURCE_DATE_EPOCH ?= 0

ifeq ($(RELEASE),1)
TARGET_TOOLCHAIN := cross
endif

HOST_CC ?= gcc
TARGET_AS ?= nasm

ifeq ($(TARGET_TOOLCHAIN),cross)
TARGET_CC      ?= $(TARGET_PREFIX)gcc
TARGET_LD      ?= $(TARGET_PREFIX)gcc
TARGET_OBJCOPY ?= $(TARGET_PREFIX)objcopy
else ifeq ($(TARGET_TOOLCHAIN),host)
TARGET_CC      ?= gcc
TARGET_LD      ?= gcc
TARGET_OBJCOPY ?= objcopy
else
$(error TARGET_TOOLCHAIN must be 'host' or 'cross' (got '$(TARGET_TOOLCHAIN)'))
endif

# Keep the historical CC/LD/AS overrides working while making their roles
# explicit. GNU make's built-in defaults must not replace our target profile.
ifneq ($(filter command line environment environment override,$(origin CC)),)
TARGET_CC := $(CC)
endif
ifneq ($(filter command line environment environment override,$(origin LD)),)
TARGET_LD := $(LD)
endif
ifneq ($(filter command line environment environment override,$(origin AS)),)
TARGET_AS := $(AS)
endif

BUILD_DIR   := build
LIMINE_DIR  := boot/limine/vendor
ISO_ROOT    := $(BUILD_DIR)/iso_root

# -mno-sse/-mno-sse2/-mno-mmx/-mno-80387: permanent, load-bearing —
# see ADR-0010. Without these, GCC's auto-vectorizer is free to emit
# SSE2 instructions for innocuous-looking code (it did, for pmm.c's
# bitmap-fill loop). Phase 3 added real FPU/SSE context management for
# USERSPACE (kernel/arch/x86_64/cpu/fpu.c — lazy FXSAVE/FXRSTOR on #NM,
# eager save on switch-out), and user ELFs are now built with -msse2
# (see USER_CFLAGS below) — but the KERNEL itself still never touches an
# SSE register by compiler decision, so these flags stay: the only FPU
# instructions in kernel code live in fpu.c's inline asm. Do not remove
# these flags, ever, while the kernel remains -mno-sse by design.
# -MMD -MP: permanent and load-bearing, for the same class of reason as the
# -mno-sse flags above. Without header dependencies, editing a .h recompiled
# NOTHING, and this kernel links objects that share struct layouts across
# translation units. v0.8 Phase 7 hit exactly that: process.h's `name` field
# changed from a pointer to an inline array, moving `cr3` by 8 bytes;
# process.c was rebuilt, vmm.c was not, and arch_thread_switch() read
# `thread_count` (== 1) as `cr3` and executed `mov $1, %cr3` — an instant,
# silent, deterministic death with no compiler or linker diagnostic anywhere.
# A stale-object ABI mismatch cannot be caught by any test that runs on the
# resulting binary, so it is prevented here instead.
CFLAGS  := -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
           -mno-red-zone -mcmodel=kernel -m64 \
           -mno-sse -mno-sse2 -mno-mmx -mno-80387 \
           -Wall -Wextra -std=gnu11 -O2 -g \
           -MMD -MP "-ffile-prefix-map=$(CURDIR)=." \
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
             kernel/drivers/xhci.c \
             kernel/drivers/vbox_hgsmi.c \
             kernel/drivers/vbox_vmmdev.c \
             kernel/drivers/rtl8139.c \
             kernel/drivers/pcnet.c \
             kernel/net/netif.c \
             kernel/net/socket.c \
             kernel/drivers/ai_frame.c \
             kernel/drivers/ai_bridge.c \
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
             kernel/arch/x86_64/cpu/fpu.c \
             kernel/arch/x86_64/acpi/acpi.c \
             kernel/arch/x86_64/cpu/lapic.c \
             kernel/arch/x86_64/cpu/ioapic.c \
             kernel/arch/x86_64/cpu/smp.c \
             kernel/proc/process.c \
             kernel/proc/procstat.c \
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
OBJECTS     := $(C_OBJECTS) $(ASM_OBJECTS) splash.bgra.o bootlogo.bgra.o

# The header dependencies -MMD generated on the previous build. Missing on a
# clean tree, which is correct: everything is compiled anyway. `-include` (not
# `include`) so a first build does not fail on their absence. The user ELVES
# get the same treatment; their .d files land in $(BUILD_DIR) so `clean`
# removes them with everything else and the source tree stays clean.
# -MF needs its directory to exist before any recipe runs, and the user ELF
# rules do not create $(BUILD_DIR) themselves. One parse-time mkdir covers all
# of them.
# -MF needs its directory to exist before any recipe runs, and the user ELF
# rules do not create $(BUILD_DIR) themselves. One parse-time mkdir covers all
# of them.
$(shell mkdir -p $(BUILD_DIR))

-include $(C_OBJECTS:.o=.d)

# Every user/*.elf is compiled in ONE step (sources straight to ELF), so there is
# no object file to hang a .d on: gcc's -MMD writes one file per translation unit
# and none of them names the ELF, so the dependency file would silently cover only
# whichever source happened to be compiled last. Instead every user payload depends
# on every user header. Over-approximate on purpose — a missed header dependency
# ships a STALE ELF onto the FAT16 image (the same failure mode the kernel's -MMD
# note describes), and rebuilding one of these takes under a second.
#
# Adding a new user/*.elf rule below? Add it to this list too.
USER_HEADERS   := $(wildcard user/*.h)
USER_ELVES_ALL := user/init.elf user/child.elf user/sutra_test.elf \
	user/sutra_observer.elf user/ipc_recv.elf user/ipc_init.elf user/ai_ipc_init.elf \
	user/cap_child.elf user/cap_init.elf user/ai_loop.elf user/ai_svc.elf \
	user/ai_init.elf user/qwen_infer.elf user/net_test.elf user/ai_dump.elf \
	user/ai_chat_probe.elf user/display_test.elf
$(USER_ELVES_ALL): $(USER_HEADERS) check-target-toolchain

KERNEL_ELF := $(BUILD_DIR)/kernel.elf
ISO        := $(BUILD_DIR)/buddy-os.iso
DISK_IMG   := $(BUILD_DIR)/disk.img

# The userspace payloads that live on the FAT16 boot disk. INIT.ELF (the desktop
# compositor) is what the kernel spawns first; CHILD.ELF is spawned by processes
# via tool_exec; SUTRA.ELF is the headless audit driver used by the QEMU
# integration tests. See make_fat_image.py for how they are placed.
USER_ELVES := $(USER_ELVES_ALL)

# Extra flags appended to the QEMU command line for `run`/`run-debug`. Left empty
# so end users get KVM auto-acceleration and a graphical window by default; set it
# for constrained hosts, e.g.  make run QEMU_EXTRA='-accel tcg -display none'.
QEMU_EXTRA ?=

.PHONY: all iso clean run run-debug qwen-inference qwen-service-fixture test-native-model check-toolchain check-target-toolchain \
	check-release-toolchain check-host-toolchain validate-model-package \
	check-vm-toolchain metadata clean-build-verify vm-release-validate release \
	test fat user phase7-network phase7-network-unavailable phase7-network-vbox

all: check-target-toolchain $(KERNEL_ELF) $(USER_ELVES)

# Target checks are separate from host-test checks so `make test` never claims
# that a host compiler is a kernel compiler, and `make all` never uses one
# silently. The host profile is checked for an x86_64 machine and the cross
# profile is checked for the requested x86_64-elf machine.
check-target-toolchain:
	@command -v $(TARGET_CC) >/dev/null 2>&1 || { \
		echo "ERROR: target compiler '$(TARGET_CC)' not found."; \
		echo "Use TARGET_TOOLCHAIN=host or install the x86_64-elf toolchain."; \
		exit 1; }
	@command -v $(TARGET_LD) >/dev/null 2>&1 || { \
		echo "ERROR: target linker '$(TARGET_LD)' not found."; exit 1; }
	@command -v $(TARGET_OBJCOPY) >/dev/null 2>&1 || { \
		echo "ERROR: target objcopy '$(TARGET_OBJCOPY)' not found."; exit 1; }
	@command -v $(TARGET_AS) >/dev/null 2>&1 || { \
		echo "ERROR: target assembler '$(TARGET_AS)' not found."; exit 1; }
	@machine="$$( $(TARGET_CC) -dumpmachine 2>/dev/null )"; \
	case "$(TARGET_TOOLCHAIN):$$machine" in \
		host:x86_64*) \
			echo "Target toolchain: host GCC fallback ($(TARGET_CC), $$machine)."; \
			echo "WARNING: this is not a true x86_64-elf cross-compiler."; ;; \
		cross:x86_64-elf*) \
			echo "Target toolchain: x86_64-elf ($(TARGET_CC), $$machine)."; ;; \
		*) \
			echo "ERROR: target compiler '$(TARGET_CC)' reports '$$machine'."; \
			if test "$(TARGET_TOOLCHAIN)" = cross; then \
				echo "Expected an x86_64-elf compiler."; \
			else \
				echo "Expected an x86_64 host compiler."; \
			fi; \
			exit 1; \
	esac
	@$(TARGET_LD) --version >/dev/null 2>&1 || { \
		echo "ERROR: target linker '$(TARGET_LD)' is not executable."; exit 1; }
	@$(TARGET_OBJCOPY) --version >/dev/null 2>&1 || { \
		echo "ERROR: target objcopy '$(TARGET_OBJCOPY)' is not executable."; exit 1; }

check-host-toolchain:
	@command -v $(HOST_CC) >/dev/null 2>&1 || { \
		echo "ERROR: host compiler '$(HOST_CC)' not found."; exit 1; }
	@host_machine="$$( $(HOST_CC) -dumpmachine 2>/dev/null )"; \
	case "$$host_machine" in \
		x86_64*) echo "Host test compiler: $(HOST_CC) ($$host_machine).";; \
		*) echo "ERROR: host compiler '$(HOST_CC)' is not x86_64 ($$host_machine)."; exit 1;; \
	esac

validate-model-package:
	python3 scripts/validate_model_package.py

check-vm-toolchain:
	python3 scripts/check_vm_toolchain.py

check-release-toolchain:
	python3 scripts/check_vm_toolchain.py --release

metadata: check-target-toolchain
	TARGET_TOOLCHAIN=$(TARGET_TOOLCHAIN) TARGET_CC=$(TARGET_CC) \
	TARGET_TRIPLE=x86_64-elf SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) \
	python3 scripts/release_metadata.py

# A release must prove that no generated object from a previous build affects
# the result. The second build is intentionally performed after another clean.
clean-build-verify:
	$(MAKE) clean
	$(MAKE) RELEASE=1 SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) all metadata
	@python3 -c "import hashlib,pathlib; root=pathlib.Path('build'); h=hashlib.sha256(); [h.update(str(p.relative_to(root)).encode()+b'\\0'+p.read_bytes()) for p in sorted(root.rglob('*')) if p.is_file()]; pathlib.Path('.release-build.sha256').write_text(h.hexdigest())"
	$(MAKE) clean
	$(MAKE) RELEASE=1 SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) all metadata
	@python3 -c "import hashlib,pathlib; root=pathlib.Path('build'); h=hashlib.sha256(); [h.update(str(p.relative_to(root)).encode()+b'\\0'+p.read_bytes()) for p in sorted(root.rglob('*')) if p.is_file()]; assert pathlib.Path('.release-build.sha256').read_text() == h.hexdigest(), 'clean builds differ'; pathlib.Path('.release-build.sha256').unlink(); print('CLEAN BUILD: PASS')"

# This target is deliberately strict: it does not substitute the host profile
# and cannot pass without a real, manifest-matching cross compiler and QEMU.
vm-release-validate: check-release-toolchain metadata iso $(DISK_IMG)
	@command -v qemu-system-x86_64 >/dev/null 2>&1 || { echo "ERROR: QEMU is required for VM release validation."; exit 1; }
	@timeout 45s qemu-system-x86_64 -cdrom $(ISO) -boot d \
		-drive file=$(DISK_IMG),if=ide,index=0,format=raw -serial file:vm-release.log \
		-no-reboot -no-shutdown -m 256M -accel tcg -display none || test $$? -eq 124
	@grep -q "INIT DONE" vm-release.log || { echo "ERROR: VM did not reach INIT DONE."; exit 1; }
	@rm -f vm-release.log
	@echo "VM RELEASE VALIDATION: PASS"

release:
	$(MAKE) RELEASE=1 SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) check-release-toolchain
	$(MAKE) RELEASE=1 SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) clean-build-verify
	$(MAKE) RELEASE=1 SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) vm-release-validate

# Compatibility alias retained for scripts and older documentation.
check-toolchain: check-target-toolchain

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(TARGET_CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: %.asm
	@mkdir -p $(dir $@)
	$(TARGET_AS) -f elf64 $< -o $@

$(KERNEL_ELF): check-target-toolchain $(OBJECTS) kernel/arch/x86_64/linker.ld
	$(TARGET_LD) $(LDFLAGS) -o $@ $(OBJECTS)

# Header dependencies for these are declared as explicit prerequisites near
# USER_ELVES_ALL above, not with -MMD: see the comment there for why a one-step
# source-to-ELF compile cannot use a dependency file.
# Phase 3 (ADR-0010 revisit): user programs may use SSE. The kernel now
# provides lazy FPU/SSE save-restore (kernel/arch/x86_64/cpu/fpu.c), so
# -mno-sse/-msoft-float are replaced by -msse2: the compiler can use SSE for
# memory ops, float math, and auto-vectorization. The KERNEL keeps
# -mno-sse (see KERNEL CFLAGS below and context_switch.asm's comment) — only
# userspace is allowed to touch the FPU, and only through the #NM lazy-restore
# path. SSE2 is the baseline ISA extension every x86-64 CPU (and QEMU's
# default qemu64 model) implements; nothing above SSE2 is assumed.
# ENFORCED, not assumed (CI forensics: ring-3 #UD at RIP 0x40856f in
# ai_svc.elf under the package gate). Debian's gcc defaults to the x86-64
# baseline, but Ubuntu's gcc 15.2 emits AVX (ymm) at its default -march,
# and the kernel deliberately enables only CR4.OSFXSR — never OSXSAVE/XCR0 —
# so ANY AVX instruction in ring 3 faults (#UD) on every host regardless of
# CPU features. -march=x86-64 resets the compiler to SSE2; -mno-avx is
# belt-and-braces against future flag injection.
USER_CFLAGS = -nostdlib -ffreestanding -O2 -Wall -Wextra -static -fno-pic -fno-pie -mno-red-zone -mcmodel=large -march=x86-64 -mno-avx -msse2
# Deploy-image builds append extra user-space defines here (run_model.sh sets
# -DQWEN_ENABLE_FULL_RESIDENT=1 for the >=4 GiB model target so weights load
# once into RAM; empty for ordinary/low-RAM dev builds, which stay chunked).
USER_CFLAGS += $(EXTRA_USER_CFLAGS)

# $^ is not usable in these recipes: the header prerequisites above would land on
# the gcc command line as inputs. Sources are named explicitly instead.
# init.elf also links user/ai_ast.c — the SAME encoder the service and host tests
# use — so the desktop builds a real AST REQUEST frame for the AI panel instead of
# a guest-only copy. ai_ipc.h (chunked IPC transport) is header-only.
user/init.elf: user/init.c user/ai_ast.c user/recycle_bin.c splash.bgra.o bootlogo.bgra.o
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/init.c user/ai_ast.c user/recycle_bin.c splash.bgra.o bootlogo.bgra.o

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

# Phase 3 host reference gate. This is intentionally separate from the large
# kernel suite: it validates bounded native-model arithmetic and tokenizer
# fixtures without pretending to execute the full package in the guest.
test-native-model:
	python3 -m ai.tests.test_native_model

# Host-native unit tests. Deliberately NOT part of `make all`/`make iso`
# — these compile with host gcc, not the x86_64-elf cross-compiler.
# Every file under test (pmm.c, process.c, thread.c, scheduler.c) has
# zero hardware dependency by design — see ADR-0008 and each file's
# header comment.
# The pkg fixture below consumes user/child.elf as its payload, so it must be
# a real prerequisite: after `make clean` (which removes user/*.elf) a test
# run without this rebuilt nothing and make_sutra_pkg.py failed on a missing
# file. Found by the Phase 4 from-clean acceptance sweep.
test: check-host-toolchain validate-model-package user/child.elf
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_pmm \
		tests/kernel/test_pmm.c kernel/mm/pmm.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_pmm
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_scheduler \
		tests/kernel/test_scheduler.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_scheduler
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_thread_pmm \
		tests/kernel/test_thread_pmm.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_thread_pmm
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_process_reap \
		tests/kernel/test_process_reap.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_process_reap
	# Phase 7 step 7: the arithmetic behind SYS_PROC_STAT. Every number the AI is
	# told about running processes comes out of procstat_fill, so state derivation,
	# tick summing and the copied-out record layout are checked against REAL
	# process/thread structs built by the real process.c/thread.c. Sanitizers ON:
	# this record is copied to userspace, so "no field is left uninitialised" is a
	# security property, not a style preference.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
		-Ikernel/include -o $(BUILD_DIR)/test_procstat \
		tests/kernel/test_procstat.c \
		kernel/proc/procstat.c kernel/proc/process.c kernel/proc/thread.c \
		kernel/mm/pmm.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_procstat
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_context_switch_host \
		tests/kernel/test_context_switch_host.c \
		tests/kernel/context_switch_host_verify.S
	$(BUILD_DIR)/test_context_switch_host
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_scheduler_integration \
		tests/kernel/test_scheduler_integration.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c \
		kernel/mm/pmm.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_scheduler_integration
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_preempt_frame \
		tests/kernel/test_preempt_frame.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_preempt_frame
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_timer_preempt \
		tests/kernel/test_timer_preempt.c \
		kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c tests/kernel/mock_spinlock.c \
		kernel/proc/scheduler.c tests/kernel/context_switch_host_verify.S \
		kernel/arch/x86_64/cpu/timer_preempt.c
	$(BUILD_DIR)/test_timer_preempt
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_smp_sched \
		tests/kernel/test_smp_sched.c \
		kernel/ipc/channel.c kernel/proc/scheduler.c kernel/proc/thread.c \
		kernel/proc/process.c kernel/mm/pmm.c tests/kernel/mock_spinlock.c \
		tests/kernel/context_switch_host_verify.S
	$(BUILD_DIR)/test_smp_sched
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_gdt \
		tests/kernel/test_gdt.c
	$(BUILD_DIR)/test_gdt
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_vmm \
		tests/kernel/test_vmm.c
	$(BUILD_DIR)/test_vmm
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_ipc \
		tests/kernel/test_ipc.c \
		tests/kernel/context_switch_host_verify.S \
		kernel/ipc/channel.c kernel/proc/scheduler.c kernel/proc/thread.c \
		kernel/proc/process.c kernel/mm/pmm.c tests/kernel/mock_spinlock.c
	$(BUILD_DIR)/test_ipc
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_capability \
		tests/kernel/test_capability.c kernel/security/capability.c
	$(BUILD_DIR)/test_capability
	# The REAL tokenizer proof (replaces the deleted user/test_tokenizer.elf, which
	# printed SUCCESS and tested nothing). Compiles the SUTOK1 table from the
	# checked-in tokenizer.json and asserts the guest loader + byte-BPE reproduce
	# the exact HuggingFace token IDs. Gated on the source being present: a clone
	# without the model tokenizer SKIPS honestly (no fake pass) rather than failing.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_tokenizer_tables \
		tests/kernel/test_tokenizer_tables.c user/qwen_runtime.c
	@if [ -f ai/model/tokenizer.json ]; then \
		python3 scripts/build_tokenizer_tables.py ai/model/tokenizer.json $(BUILD_DIR)/tok.bin && \
		$(BUILD_DIR)/test_tokenizer_tables $(BUILD_DIR)/tok.bin; \
	else \
		echo "SKIP test_tokenizer_tables: ai/model/tokenizer.json not present (model blob not in this checkout)"; \
	fi
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
		-Ikernel/include -o $(BUILD_DIR)/test_qwen_sampler \
		tests/kernel/test_qwen_sampler.c user/qwen_runtime.c
	$(BUILD_DIR)/test_qwen_sampler
	# Phase 7: the AST/schema boundary that guards every AI-originated action.
	# Sanitizers are ON for this one: "the decoder never reads outside the frame"
	# is a security claim, so it is machine-checked, not asserted in a comment.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
		-Ikernel/include -o $(BUILD_DIR)/test_ai_ast \
		tests/kernel/test_ai_ast.c user/ai_ast.c
	$(BUILD_DIR)/test_ai_ast
	# Phase 7: the tool registry. Links the REAL kernel capability map, so a
	# tool declaring caps its syscalls do not need (or missing ones they do)
	# fails here rather than at runtime. Handlers come from a stub, which is
	# what makes "every registered tool has an implementation" a link error.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
		-Ikernel/include -o $(BUILD_DIR)/test_ai_tools \
		tests/kernel/test_ai_tools.c tests/kernel/stub_ai_exec.c \
		user/ai_tools.c user/ai_ast.c kernel/security/capability.c
	$(BUILD_DIR)/test_ai_tools
	# The model-to-tool directive parser is header-only and is also used directly
	# by the freestanding service. Keep its escaped source-text delimiter rule in
	# the host suite so a code file containing '|' cannot silently split a call.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
		-Iuser -Ikernel/include -o $(BUILD_DIR)/test_ai_directive \
		tests/host/test_ai_directive.c tests/kernel/stub_ai_exec.c \
		user/ai_tools.c user/ai_ast.c kernel/security/capability.c
	$(BUILD_DIR)/test_ai_directive
	# Terminal natural-language file view: the same header compiled into INIT.ELF
	# is checked here so clear read requests ("show me HELLO.PY") are accepted
	# while ordinary prose still falls through to the AI service.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
		-Iuser -Ikernel/include -o $(BUILD_DIR)/test_terminal_nl_read \
		tests/host/test_terminal_nl_read.c
	$(BUILD_DIR)/test_terminal_nl_read
	# Phase 7: the kernel-side framer — the ONLY AI-path code inside the kernel.
	# Includes both the kernel header and the userspace schema header and fails if
	# the two sets of constants ever drift. Sanitizers ON: "never writes past its
	# buffer, whatever the stream claims" is the whole point of the file.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
		-Ikernel/include -o $(BUILD_DIR)/test_ai_frame \
		tests/kernel/test_ai_frame.c kernel/drivers/ai_frame.c user/ai_ast.c
	$(BUILD_DIR)/test_ai_frame
	# v0.8 desktop: the chunked IPC transport (desktop<->AI service). Pure byte
	# split/reassemble — sanitizers ON because "reassembly never writes past its
	# 4 KiB buffer, whatever a chunk header claims" is exactly the boundary to prove.
	$(HOST_CC) -Wall -Wextra -DAI_IPC_NO_SYSCALLS -fsanitize=address,undefined \
		-Ikernel/include -o $(BUILD_DIR)/test_ai_ipc \
		tests/kernel/test_ai_ipc.c
	$(BUILD_DIR)/test_ai_ipc
	# v0.8 desktop: demand-paged BSS boundary arithmetic (elf_bss_split). Proves the
	# loader commits every file page + straddler and demand-pages only a writable
	# BSS tail — the split that stops the AI service's ~591MB .bss OOM-ing the loader.
	$(HOST_CC) -Wall -Wextra -fsanitize=address,undefined \
		-Ikernel/include -o $(BUILD_DIR)/test_elf_bss \
		tests/kernel/test_elf_bss.c
	$(BUILD_DIR)/test_elf_bss
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_devices \
		tests/kernel/test_devices.c
	$(BUILD_DIR)/test_devices
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_keyboard \
		tests/kernel/test_keyboard.c kernel/drivers/keyboard_decode.c
	$(BUILD_DIR)/test_keyboard
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_ata \
		tests/kernel/test_ata.c
	$(BUILD_DIR)/test_ata
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_block \
		tests/kernel/test_block.c
	$(BUILD_DIR)/test_block
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_mbr \
		tests/kernel/test_mbr.c
	$(BUILD_DIR)/test_mbr
	@command -v mformat >/dev/null 2>&1 || { \
		echo "ERROR: mtools (mformat/mcopy) is required to author the FAT16"; \
		echo "host-test fixture. Install it (e.g. apt-get install mtools)."; \
		exit 1; }
	python3 tests/integration/make_fat_image.py $(BUILD_DIR)/fat16_fixture.img 16
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_fat \
		tests/kernel/test_fat.c
	$(BUILD_DIR)/test_fat $(BUILD_DIR)/fat16_fixture.img
	python3 tests/integration/make_fat_image.py $(BUILD_DIR)/fat64_fixture.img 300 --fat64-fixture
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_fat64 \
		tests/kernel/test_fat64.c
	$(BUILD_DIR)/test_fat64 $(BUILD_DIR)/fat64_fixture.img
	python3 scripts/make_sutra_pkg.py --elf user/child.elf --name pkgdemo \
		--entry PKGDEMO.ELF --version 1.0 \
		--description "fixture package for the host .SUTRA format test" \
		-o $(BUILD_DIR)/pkg_fixture.sutra
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_sutra_pkg \
		tests/kernel/test_sutra_pkg.c
	$(BUILD_DIR)/test_sutra_pkg $(BUILD_DIR)/pkg_fixture.sutra
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_fat_write \
		tests/kernel/test_fat_write.c
	$(BUILD_DIR)/test_fat_write $(BUILD_DIR)/fat16_fixture.img
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_vfs \
		tests/kernel/test_vfs.c
	$(BUILD_DIR)/test_vfs $(BUILD_DIR)/fat16_fixture.img
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_pci \
		tests/kernel/test_pci.c
	$(BUILD_DIR)/test_pci
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_xhci \
		tests/kernel/test_xhci.c
	$(BUILD_DIR)/test_xhci
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_rtl8139 \
		tests/kernel/test_rtl8139.c
	$(BUILD_DIR)/test_rtl8139
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_pcnet \
		tests/kernel/test_pcnet.c
	$(BUILD_DIR)/test_pcnet
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_net \
		tests/kernel/test_net.c
	$(BUILD_DIR)/test_net
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_net_foundation \
		tests/kernel/test_net_foundation.c
	$(BUILD_DIR)/test_net_foundation
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_net_tcp_dns \
		tests/kernel/test_net_tcp_dns.c
	$(BUILD_DIR)/test_net_tcp_dns
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_net_socket \
		tests/kernel/test_net_socket.c kernel/net/socket.c
	$(BUILD_DIR)/test_net_socket
	# Phase 2: socket ownership — fds belong to the opening process, release_all
	# frees exactly that process's slots, closed/expired slots lose their owner.
	$(HOST_CC) -Wall -Wextra -DHOST_TEST -Ikernel/include -o $(BUILD_DIR)/test_net_socket_owner \
		tests/kernel/test_net_socket_owner.c kernel/net/socket.c
	$(BUILD_DIR)/test_net_socket_owner
	# Phase 7: the HOST half of the AI bridge. Standard-library python3 only, so it
	# runs in this suite rather than beside it: it pins the wire codec against bytes
	# the C encoder really produced, enforces the System Contract hash, and proves
	# model text can only reach the OS through parse_action().
	python3 -m ai.tests.test_bridge

# Phase 7 network acceptance.  These are intentionally separate targets:
# unavailable-network is a negative contract and must not be treated as a skip.
phase7-network: iso
	python3 tests/integration/phase7_network_test.py --target qemu

phase7-network-unavailable: iso
	python3 tests/integration/phase7_network_test.py --target qemu --unavailable

phase7-network-vbox: iso
	python3 tests/integration/phase7_network_test.py --target vbox

clean:
	rm -rf $(BUILD_DIR)
	# The user payloads are generated too (every user/*.elf has a rule above and
	# *.elf is gitignored — none is a committed binary). Leaving them behind made
	# `make clean` a half-clean: the ELF stayed newer than its sources, so nothing
	# rebuilt it and the FAT16 image kept shipping the previous build.
	rm -f user/*.elf


# splash.bgra / bootlogo.bgra / bg_wallpaper.bgra are generated assets, not
# committed blobs (release-engineering rule: a clean checkout must be able to
# build user/init.elf without binary assets). The generators are tracked and
# deterministic: splash renders from user/wallpaper_src.webp when present and
# falls back to a procedural scene; bootlogo renders the tracked hex-S logo.
# GitHub CI (ubuntu-latest) builds these targets from a pristine clone.

splash.bgra:
	python3 scripts/gen_desktop_wallpaper.py

bootlogo.bgra:
	python3 scripts/gen_bootlogo.py

%.bgra.o: %.bgra check-target-toolchain
	$(TARGET_OBJCOPY) -I binary -O elf64-x86-64 -B i386 $< $@


user/sutra_test.elf: user/sutra_test.c user/sutra.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/sutra_test.c user/sutra.c

# Phase 6 observation/vision/context exit-criterion payload (see tests/integration/
# v0.8_observe_test.py). Used as INIT.ELF: runs SUTRA Vision on the REAL framebuffer
# and drains the REAL observation ring into the Context engine. Links user/sutra.c
# for the obs/vision/ctx/tool library, like sutra_test.elf.
user/sutra_observer.elf: user/sutra_observer.c user/sutra.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/sutra_observer.c user/sutra.c

# child.elf — minimal ring-3 payload spawned by INIT via tool_exec("/CHILD.ELF").
# Freestanding _start (inline asm: sys_write "CHILD RUNNING" + sys_exit(42)); no
# wallpaper/libc dependency. A clean checkout must be able to rebuild this from
# source rather than relying on the committed binary (release-engineering rule).
user/child.elf: user/child.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

# display_test.elf — Phase 4.4 display-negotiation proof payload (see
# tests/integration/display_modes_qemu_test.py). Spawned as /DISPLAY.ELF over
# the AI bridge; holds CAP_BASELINE | CAP_FB (policy row in capability.c).
# Freestanding, standalone, like child.elf.
user/display_test.elf: user/display_test.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

# Phase 3 IPC block/resume exit-criterion payloads (see tests/integration/
# v0.8_ipc_test.py). ipc_init.elf is used as INIT.ELF (the ring-3 sender) and
# ipc_recv.elf as CHILD.ELF (the ring-3 receiver that blocks on ipc_recv and
# resumes when the sender delivers). Freestanding, standalone, like child.elf.
user/ipc_recv.elf: user/ipc_recv.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

user/ipc_init.elf: user/ipc_init.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

# Phase 1 ACPI-shutdown verification payload (see tests/integration/
# acpi_poweroff_test.py). Used as INIT.ELF: writes a marker, issues
# SYS_POWEROFF (40) and expects the kernel's acpi_shutdown() to power the VM
# off before the syscall returns. Freestanding, standalone, like child.elf.
user/poweroff_test.elf: user/poweroff_test.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

# v0.8 desktop Pillar 3: headless AI-IPC round-trip driver (see tests/integration/
# v0.8_ai_ipc_roundtrip_test.py). Used as INIT.ELF: spawns /AI_SVC.ELF, encodes a
# real REQUEST with ai_encode, ships it over CH_AI_REQ via the ai_ipc.h chunk
# transport, and decodes the honest MODEL_UNAVAILABLE RESULT it gets back over
# CH_AI_RES. Links user/ai_ast.c — the SAME codec the desktop and host tests use.
user/ai_ipc_init.elf: user/ai_ipc_init.c user/ai_ast.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/ai_ipc_init.c user/ai_ast.c

user/ai_chat_probe.elf: user/ai_chat_probe.c user/ai_ast.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/ai_chat_probe.c user/ai_ast.c

# Phase 5 capability-enforcement exit-criterion payloads (see tests/integration/
# v0.8_cap_test.py). cap_init.elf is used as INIT.ELF (spawned with CAP_ALL) and
# cap_child.elf as CHILD.ELF (baseline caps: a HELD sys_write works, a MISSING
# sys_mmap_fb is denied -EPERM + audited). Freestanding, standalone, like child.elf.
user/cap_child.elf: user/cap_child.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

user/cap_init.elf: user/cap_init.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

# Phase 7 step-4 AI-bridge exit-criterion payload (see tests/integration/
# v0.8_ai_test.py). Used as INIT.ELF: encodes a real schema frame with ai_encode(),
# sends it over SYS_AI_SEND, and decodes what SYS_AI_RECV hands back. Links
# user/ai_ast.c — the SAME encoder/decoder the host tests run, no guest-only copy.
user/ai_loop.elf: user/ai_loop.c user/ai_ast.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/ai_loop.c user/ai_ast.c

# Phase 7 step-5 AI SERVICE (see tests/integration/v0.8_ai_service_test.py).
# ai_svc.elf is the real service: it links the SAME registry (ai_tools.c), the SAME
# schema (ai_ast.c) and the SAME Phase 6 library (sutra.c) the host tests use, plus
# ai_exec.c — the real syscall-issuing handlers, which exist only here (the host
# test links tests/kernel/stub_ai_exec.c in their place).
# ai_init.elf is the launcher used as INIT.ELF so the service is SPAWNED, giving it
# policy-derived capabilities instead of INIT's structural CAP_ALL.
user/ai_svc.elf: user/ai_service.c user/ai_exec.c user/ai_tools.c user/ai_ast.c user/sutra.c user/qwen_runtime.c user/web_fetch.c user/recycle_bin.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/ai_service.c user/ai_exec.c user/ai_tools.c \
		user/ai_ast.c user/sutra.c user/qwen_runtime.c user/web_fetch.c user/recycle_bin.c

user/ai_init.elf: user/ai_init.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ $<

user/qwen_infer.elf: user/qwen_infer.c user/qwen_runtime.c user/qwen_runtime.h
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/qwen_infer.c user/qwen_runtime.c

# Aggregate: build every userspace payload.
user: $(USER_ELVES)

# The bootable FAT16 data disk the kernel mounts at runtime. make_fat_image.py
# authors a --scratch volume (SCRATCH.TAG write-authorization + KEEP.TXT) and
# copies in whichever user ELFs exist as INIT.ELF / SUTRA.ELF / CHILD.ELF. This
# is what makes `make run` boot into real userspace instead of being diskless.
#
# Phase 4: 512 MiB volume with 32 KB clusters (--clusters=64) so the OS can hold
# tens-of-MB files (a ~1M-line source tree, large binaries) instead of the old
# ~32 MB / 512-byte-cluster ceiling. The kernel reads sectors_per_cluster from
# the BPB dynamically, so this is ZERO kernel change. Cluster count at 512 MiB /
# 32 KB ≈ 16384 → still solid FAT16 (the only type the kernel mounts).
# ponytail: 512 MiB/-c 64 is the space-vs-size knob; bump size and/or -c 128 for
# a >2 GB volume (which also needs g_data_run in fat.c enlarged past 32 KB).
$(DISK_IMG): $(USER_ELVES) tests/integration/make_fat_image.py
	@mkdir -p $(BUILD_DIR)
	@command -v mformat >/dev/null 2>&1 || { \
		echo "ERROR: mtools (mformat/mcopy) is required to author the boot disk."; \
		echo "Install it (e.g. apt-get install mtools)."; exit 1; }
	python3 tests/integration/make_fat_image.py $(DISK_IMG) 512 --scratch --clusters=64

fat: $(DISK_IMG)

# Phase 3 bounded guest inference proof gate (never the production 596M model).
qwen-inference: iso user/qwen_infer.elf
	python3 tests/integration/make_fat_image.py build/qwen_fixture.img 16 --qwen-fixture
	python3 tests/integration/qwen_fixture_test.py

# Phase 3 local-runtime proof: the real AI service selects an explicit marker,
# runs only QWENFIX.BF1, and never opens the COM2 host bridge. This is fixture
# inference, not production model inference.
qwen-service-fixture: iso user/ai_svc.elf user/ai_init.elf
	python3 tests/integration/make_fat_image.py build/ai_service_fixture.img 16 \
		--qwen-fixture --ai-service-fixture
	python3 tests/integration/ai_service_fixture_test.py


user/net_test.elf: user/net_test.c user/sutra.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/net_test.c user/sutra.c

user/ai_dump.elf: user/ai_dump.c user/sutra.c user/qwen_runtime.c
user/ai_dump.elf: user/ai_dump.c user/sutra.c user/qwen_runtime.c
	$(TARGET_CC) $(USER_CFLAGS) -o $@ user/ai_dump.c user/sutra.c user/qwen_runtime.c
