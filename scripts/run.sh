#!/usr/bin/env bash
# scripts/run.sh — boots build/buddy-os.iso in either target.
#
# Usage:
#   scripts/run.sh --target qemu        (default; fast inner loop)
#   scripts/run.sh --target qemu-debug  (QEMU + GDB stub, port 1234)
#   scripts/run.sh --target vbox        (VirtualBox acceptance gate)
#
# Same ISO artifact for all three targets (ADR-0003) — this script does
# not rebuild per-target variants.

set -euo pipefail
cd "$(dirname "$0")/.."

TARGET="qemu"
if [[ "${1:-}" == "--target" ]]; then
    TARGET="$2"
fi

ISO="build/buddy-os.iso"

if [[ ! -f "$ISO" ]]; then
    echo "ERROR: $ISO not found. Run scripts/build.sh first."
    exit 1
fi

case "$TARGET" in
    qemu)
        qemu-system-x86_64 -cdrom "$ISO" -serial stdio -no-reboot -no-shutdown -m 256M
        ;;
    qemu-debug)
        echo "QEMU starting with GDB stub on :1234, waiting for connection (-S)."
        echo "In another terminal: x86_64-elf-gdb build/kernel.elf -ex 'target remote :1234'"
        qemu-system-x86_64 -cdrom "$ISO" -serial stdio -no-reboot -no-shutdown -m 256M -s -S
        ;;
    vbox)
        command -v VBoxManage >/dev/null 2>&1 || {
            command -v VBoxManage.exe >/dev/null 2>&1 || {
                echo "ERROR: VBoxManage or VBoxManage.exe is required."
                exit 1
            }
            VBOXMANAGE="VBoxManage.exe"
        }
        VBOXMANAGE="${VBOXMANAGE:-VBoxManage}"
        VM_NAME="${SUTRA_VBOX_VM_NAME:-sutra-os-v0.8}"
        DISK_IMG="build/disk.img"
        DISK_VDI="build/sutra-os-runtime.vdi"
        SERIAL_LOG="build/vbox-serial.log"
        [[ -f "$DISK_IMG" ]] || {
            echo "ERROR: $DISK_IMG not found. Run: make iso build/disk.img"
            exit 1
        }
        "$VBOXMANAGE" showvminfo "$VM_NAME" >/dev/null 2>&1 || {
            "$VBOXMANAGE" createvm --name "$VM_NAME" --ostype "Other_64" --register
            "$VBOXMANAGE" modifyvm "$VM_NAME" --memory 256 --cpus 1 \
                --firmware bios --boot1 dvd --boot2 disk --nic1 nat \
                --nictype1 Am79C970A
            "$VBOXMANAGE" modifyvm "$VM_NAME" --uart1 0x3F8 4 \
                --uartmode1 file "$SERIAL_LOG"
            "$VBOXMANAGE" storagectl "$VM_NAME" --name "IDE" --add ide
        }
        if [[ ! -f "$DISK_VDI" ]]; then
            "$VBOXMANAGE" convertfromraw "$(pwd)/$DISK_IMG" "$(pwd)/$DISK_VDI" \
                --format VDI --variant Standard
        fi
        "$VBOXMANAGE" storageattach "$VM_NAME" --storagectl "IDE" --port 0 \
            --device 0 --type dvddrive --medium "$(pwd)/$ISO" --forceunmount
        "$VBOXMANAGE" storageattach "$VM_NAME" --storagectl "IDE" --port 1 \
            --device 0 --type hdd --medium "$(pwd)/$DISK_VDI" --forceunmount
        "$VBOXMANAGE" startvm "$VM_NAME"
        echo "VirtualBox VM: $VM_NAME"
        echo "Serial log: $SERIAL_LOG"
        ;;
    *)
        echo "Unknown target: $TARGET (expected qemu, qemu-debug, or vbox)"
        exit 1
        ;;
esac
