#!/usr/bin/env bash
# Build and boot the model-baked runtime image.
#
# Usage:
#   scripts/run_model.sh qemu
#   scripts/run_model.sh vbox-bios
#   scripts/run_model.sh vbox-uefi
#   SUTRA_MODEL_DISPLAY=gui scripts/run_model.sh vbox-bios
#
# Set SUTRA_MODEL_INIT_ELF to override the model disk's INIT.ELF with a test
# driver, e.g. user/ai_chat_probe.elf.
# Set SUTRA_PROFILE_INFERENCE=1 for stage timings in the full-resident VirtualBox
# BIOS profile; profiling is intentionally rejected for chunked configurations.
# VirtualBox defaults to the primary 4096 MiB / 4-vCPU profile. Set
# SUTRA_MODEL_RAM_MB=6144 to run the 6 GiB comparison profile, or set
# SUTRA_MODEL_CPUS=1..4 to select another VirtualBox vCPU count.
# The model image is deliberately separate from the 16 MiB regression disk.
# It is a 1536 MiB FAT16 volume, uses the real package under ai/model/, and
# boots with enough guest RAM for the native userspace runtime.
#
# Production images require SUTRA_APPROVAL_KEY_HEX or
# SUTRA_APPROVAL_KEY_FILE. The key is deployment input copied as AI_KEY.BIN;
# it is never compiled into the service.

set -euo pipefail
cd "$(dirname "$0")/.."

TARGET="${1:-qemu}"
MODE="run"
if [[ "${2:-}" == "--prepare-only" ]]; then
    MODE="prepare"
elif [[ "${2:-}" == "--check" ]]; then
    MODE="check"
fi
DISK="${SUTRA_MODEL_DISK:-build/model-disk.img}"
# Phase 4 "bigger disk": 1536 MiB held the 1.19 GB model with ~300 MiB of
# workspace left over. 2000 MiB is the FAT16 ceiling at 32 KB clusters
# (65524 clusters max); above that the provisioner switches to 64 KB
# clusters (kernel fs/fat.c g_data_run was grown for exactly this), which
# stretches a single FAT16 volume to ~3.9 GB. Note the honest trade: a
# 64 KB-cluster FAT16 volume is readable by SUTRA OS and mtools, NOT by
# Windows/Linux vfat mounts.
DISK_MB="${SUTRA_MODEL_DISK_MB:-2000}"
DISK_CLUSTERS=64
if [[ "$DISK_MB" -gt 2040 ]]; then
    DISK_CLUSTERS=128
fi
VM_NAME="${SUTRA_MODEL_VM:-sutra-os-model-${TARGET#vbox-}}"
SERIAL="${SUTRA_MODEL_SERIAL:-build/${VM_NAME}-serial.log}"
NATIVE_PORT="${SUTRA_NATIVE_PORT:-45573}"
PROFILE_INFERENCE="${SUTRA_PROFILE_INFERENCE:-0}"
DISPLAY_MODE="${SUTRA_MODEL_DISPLAY:-headless}"
if [[ "$TARGET" == qemu ]]; then
    RAM_MB="${SUTRA_MODEL_RAM_MB:-2048}"
    MODEL_CPUS="${SUTRA_MODEL_CPUS:-1}"
else
    RAM_MB="${SUTRA_MODEL_RAM_MB:-4096}"
    MODEL_CPUS="${SUTRA_MODEL_CPUS:-4}"
fi
case "$DISK" in
    /*) ;;
    *) DISK="$PWD/$DISK" ;;
esac
case "$SERIAL" in
    /*) ;;
    *) SERIAL="$PWD/$SERIAL" ;;
esac

die() { echo "UNAVAILABLE: $*" >&2; exit 2; }
need() { command -v "$1" >/dev/null 2>&1 || die "$1 is required but is not installed or not on PATH"; }

[[ "$TARGET" == qemu || "$TARGET" == vbox-bios || "$TARGET" == vbox-uefi ]] ||
    die "unknown target '$TARGET' (use qemu, vbox-bios, or vbox-uefi)"
[[ "$DISPLAY_MODE" == headless || "$DISPLAY_MODE" == gui ]] ||
    die "SUTRA_MODEL_DISPLAY must be headless or gui"
[[ "$TARGET" != qemu || "$DISPLAY_MODE" == headless ]] ||
    die "SUTRA_MODEL_DISPLAY=gui is supported for VirtualBox targets only"
[[ "$PROFILE_INFERENCE" == 0 || "$PROFILE_INFERENCE" == 1 ]] ||
    die "SUTRA_PROFILE_INFERENCE must be 0 or 1"
[[ "$RAM_MB" =~ ^[0-9]+$ && "$RAM_MB" -ge 1024 ]] ||
    die "SUTRA_MODEL_RAM_MB must be an integer of at least 1024"
[[ "$DISK_MB" =~ ^[0-9]+$ && "$DISK_MB" -ge 1536 && "$DISK_MB" -le 3900 ]] ||
    die "SUTRA_MODEL_DISK_MB must be an integer from 1536 to 3900 (FAT16 range)"
[[ "$MODEL_CPUS" =~ ^[1-4]$ ]] ||
    die "SUTRA_MODEL_CPUS must be an integer from 1 to 4"
if [[ "$TARGET" == qemu && "$MODEL_CPUS" != 1 ]]; then
    die "SUTRA_MODEL_CPUS currently applies only to VirtualBox targets"
fi
if [[ "$PROFILE_INFERENCE" == 1 ]]; then
    [[ "$TARGET" == vbox-bios && "$RAM_MB" =~ ^[0-9]+$ &&
       "$RAM_MB" -ge 4096 &&
       "${SUTRA_CHUNKED:-0}" != "1" ]] ||
        die "inference profiling requires a 4096+ MiB full-resident vbox-bios profile"
fi
need make
need python3
need mformat
need mcopy
need mdir
if [[ "${TARGET_TOOLCHAIN:-host}" == cross ]]; then
    need x86_64-elf-gcc
    need x86_64-elf-ld
    need x86_64-elf-objcopy
else
    need gcc
    need ld
    need objcopy
fi
need nasm
if [[ "$TARGET" == qemu ]]; then
    # Artifact-only preparation does not launch QEMU, so it must work on a
    # build machine that has the WSL toolchain but keeps the VM hypervisor on
    # another host. The explicit --check mode still verifies QEMU.
    [[ "$MODE" == prepare ]] || need qemu-system-x86_64
else
    VBOXMANAGE="${VBOXMANAGE:-$(command -v VBoxManage || command -v VBoxManage.exe || true)}"
    if [[ -z "$VBOXMANAGE" ]]; then
        for candidate in \
            "/mnt/c/Program Files/Oracle/VirtualBox/VBoxManage.exe" \
            "/mnt/c/Program Files/VirtualBox/VBoxManage.exe"; do
            if [[ -x "$candidate" ]]; then
                VBOXMANAGE="$candidate"
                break
            fi
        done
    fi
    [[ -n "$VBOXMANAGE" ]] || die "VBoxManage is required for $TARGET"
fi

vbox_path() {
    case "$VBOXMANAGE" in
        *.exe|*.EXE|*.bat|*.BAT|*.cmd|*.CMD)
            if command -v wslpath >/dev/null 2>&1; then
                wslpath -w "$1" | tr -d '\r'
            elif command -v cygpath >/dev/null 2>&1; then
                cygpath -w "$1"
            else
                die "wslpath or cygpath is required to pass Windows paths to $VBOXMANAGE"
            fi
            ;;
        *)
            printf '%s\n' "$1"
            ;;
    esac
}

[[ "$MODE" == check ]] && { echo "Prerequisites available for $TARGET"; exit 0; }

if [[ -z "${SUTRA_APPROVAL_KEY_HEX:-}" && -z "${SUTRA_APPROVAL_KEY_FILE:-}" ]]; then
    die "SUTRA_APPROVAL_KEY_HEX or SUTRA_APPROVAL_KEY_FILE is required to provision AI_KEY.BIN"
fi

python3 scripts/validate_model_package.py ai/model ||
    die "checked-in production model package failed manifest/hash validation"
# Full-resident loading needs about 4 GiB of touchable guest RAM. The default
# 2 GiB profile uses bounded chunked reads instead; this avoids attempting a
# resident allocation that can exhaust the guest page tables before fallback.
#
# EXTRA_USER_CFLAGS is NOT a make prerequisite of ai_svc.elf, so an ai_svc.elf left
# over from a prior (chunked) dev build would NOT be rebuilt here — and the model
# image would silently ship the SLOW chunked binary despite this flag. Force the
# resident-sensitive objects to rebuild so the flag actually takes effect.
rm -f user/ai_svc.elf user/qwen_infer.elf user/ai_dump.elf
PROFILE_CFLAGS=""
if [[ "$PROFILE_INFERENCE" == 1 ]]; then
    PROFILE_CFLAGS=" -DQWEN_GUEST_PROFILE=1"
fi
if [[ "${SUTRA_CHUNKED:-0}" == "1" || "$RAM_MB" -lt 4096 ]]; then
    # Use chunked reads when requested or when configured RAM is below the
    # full-resident profile's approximate minimum.
    make iso TARGET_TOOLCHAIN="${TARGET_TOOLCHAIN:-host}" \
        EXTRA_USER_CFLAGS="${SUTRA_EXTRA_USER_CFLAGS:-}"
else
    make iso TARGET_TOOLCHAIN="${TARGET_TOOLCHAIN:-host}" \
        EXTRA_USER_CFLAGS="-DQWEN_ENABLE_FULL_RESIDENT=1${PROFILE_CFLAGS}${SUTRA_EXTRA_USER_CFLAGS:+ $SUTRA_EXTRA_USER_CFLAGS}"
fi
python3 tests/integration/make_fat_image.py "$DISK" "$DISK_MB" --scratch --model --clusters=$DISK_CLUSTERS ||
    die "could not provision model disk (check mtools and ai/model package)"
[[ -f build/buddy-os.iso && -f "$DISK" ]] ||
    die "build did not produce the ISO and model disk"
mdir -i "$DISK" ::/MODEL.BF1 >/dev/null 2>&1 ||
    die "model disk is missing MODEL.BF1"
mdir -i "$DISK" ::/MODEL.IDX >/dev/null 2>&1 ||
    die "model disk is missing MODEL.IDX"
printf 'Artifacts:\n'
sha256sum build/buddy-os.iso "$DISK" 2>/dev/null ||
    python3 -c 'import hashlib,sys; [print((lambda h: ([(h.update(b)) for b in iter(lambda:f.read(1048576),b"")],h.hexdigest())[1])(hashlib.sha256())+"  "+p) for p in sys.argv[1:] for f in [open(p,"rb")]]' \
        build/buddy-os.iso "$DISK"
if [[ "$MODE" == prepare && "$TARGET" == qemu ]]; then
    echo "Prepared $DISK and build/buddy-os.iso"
    exit 0
fi

case "$TARGET" in
    qemu)
        exec qemu-system-x86_64 \
            -cdrom build/buddy-os.iso -boot d \
            -drive "file=$DISK,if=ide,index=0,format=raw" \
            -serial "file:$PWD/build/production-inference.serial.log" \
            -chardev "socket,id=aibr,host=127.0.0.1,port=$NATIVE_PORT,server=on,wait=off" \
            -serial chardev:aibr \
            -display none -no-reboot -no-shutdown \
            -m "${RAM_MB}M"
        ;;
    vbox-bios|vbox-uefi)
        VDI="build/${VM_NAME}.vdi"
        FIRMWARE="bios"
        if [[ "$TARGET" == "vbox-uefi" ]]; then
            FIRMWARE="efi"
        fi
        DISK_PATH="$(vbox_path "$DISK")"
        VDI_PATH="$(vbox_path "$PWD/$VDI")"
        ISO_PATH="$(vbox_path "$PWD/build/buddy-os.iso")"
        SERIAL_PATH="$(vbox_path "$SERIAL")"
        if ! "$VBOXMANAGE" showvminfo "$VM_NAME" >/dev/null 2>&1; then
            "$VBOXMANAGE" createvm --name "$VM_NAME" --ostype "Other_64" --register
        else
            VM_STATE="$("$VBOXMANAGE" showvminfo "$VM_NAME" --machinereadable |
                sed -n 's/^VMState="\([^"]*\)"/\1/p')"
            case "$VM_STATE" in
                running|paused|stuck)
                    "$VBOXMANAGE" controlvm "$VM_NAME" poweroff ||
                        die "could not stop stale VirtualBox VM $VM_NAME"
                    sleep 1
                    ;;
                saved)
                    "$VBOXMANAGE" discardstate "$VM_NAME" >/dev/null 2>&1 || true
                    ;;
            esac
        fi
        # Reapply the complete machine profile on every run.  This repairs VMs
        # made by older launchers, including missing COM2 and wrong firmware.
        "$VBOXMANAGE" modifyvm "$VM_NAME" --memory "$RAM_MB" --cpus "$MODEL_CPUS" \
            --firmware "$FIRMWARE" --ioapic on \
            --uart1 0x3F8 4 --uartmode1 file "$SERIAL_PATH" \
            --uart2 0x2F8 3 --uartmode2 tcpserver "$NATIVE_PORT" \
            --boot1 dvd --boot2 disk --boot3 none
        if ! "$VBOXMANAGE" showvminfo "$VM_NAME" --machinereadable |
                grep -q 'storagecontrollername.*="IDE"'; then
            "$VBOXMANAGE" storagectl "$VM_NAME" --name "IDE" --add ide
        fi
        DISK_SHA256="$(sha256sum "$DISK" 2>/dev/null | awk '{print $1}' || true)"
        VDI_STAMP="$VDI.sha256"
        VDI_STALE=0
        [[ -f "$VDI" ]] || VDI_STALE=1
        [[ -f "$VDI_STAMP" ]] || VDI_STALE=1
        if [[ "$VDI_STALE" -eq 0 && -n "$DISK_SHA256" ]]; then
            [[ "$(cat "$VDI_STAMP" 2>/dev/null)" == "$DISK_SHA256" ]] || VDI_STALE=1
        elif [[ "$VDI_STALE" -eq 0 && "$DISK" -nt "$VDI" ]]; then
            VDI_STALE=1
        fi
        if [[ "$VDI_STALE" -eq 1 ]]; then
            "$VBOXMANAGE" storageattach "$VM_NAME" --storagectl "IDE" --port 0 \
                --device 0 --medium none >/dev/null 2>&1 || true
            if [[ -f "$VDI" ]]; then
                "$VBOXMANAGE" closemedium disk "$VDI_PATH" --delete \
                    >/dev/null 2>&1 || true
            fi
            rm -f "$VDI"
            [[ ! -e "$VDI" ]] ||
                die "could not remove stale VirtualBox disk $VDI"
            "$VBOXMANAGE" convertfromraw "$DISK_PATH" "$VDI_PATH" --format VDI
            [[ -f "$VDI" ]] ||
                die "VBoxManage did not create $VDI"
            [[ -n "$DISK_SHA256" ]] && printf '%s\n' "$DISK_SHA256" > "$VDI_STAMP"
        fi
        if ! "$VBOXMANAGE" showmediuminfo "$VDI_PATH" >/dev/null 2>&1; then
            "$VBOXMANAGE" closemedium disk "$VDI_PATH" --delete \
                >/dev/null 2>&1 || true
            "$VBOXMANAGE" openmedium disk "$VDI_PATH" >/dev/null 2>&1 ||
                die "could not register VirtualBox disk $VDI"
        fi
        "$VBOXMANAGE" storageattach "$VM_NAME" --storagectl "IDE" --port 0 --device 0 \
            --type hdd --medium "$VDI_PATH"
        "$VBOXMANAGE" storageattach "$VM_NAME" --storagectl "IDE" --port 1 --device 0 \
            --type dvddrive --medium "$ISO_PATH"
        if [[ "$MODE" == prepare ]]; then
            echo "Prepared $DISK, build/buddy-os.iso, and $VDI"
            exit 0
        fi
        rm -f "$SERIAL"
        "$VBOXMANAGE" startvm "$VM_NAME" --type "$DISPLAY_MODE" ||
            die "VirtualBox could not start $VM_NAME"
        echo "Serial log: $SERIAL"
        ;;
    *)
        echo "usage: $0 {qemu|vbox-bios|vbox-uefi}" >&2
        exit 2
        ;;
esac
