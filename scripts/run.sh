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
        VM_NAME="buddy-os-v0.1"
        echo "Configuring VirtualBox VM '$VM_NAME' per docs/development/virtualbox.md ..."
        VBoxManage showvminfo "$VM_NAME" >/dev/null 2>&1 || {
            VBoxManage createvm --name "$VM_NAME" --ostype "Other64_x64" --register
            VBoxManage modifyvm "$VM_NAME" --memory 256 --cpus 1 --firmware bios
            VBoxManage modifyvm "$VM_NAME" --uart1 0x3F8 4 --uartmode1 file "build/vbox-serial.log"
            VBoxManage storagectl "$VM_NAME" --name "IDE" --add ide
        }
        VBoxManage storageattach "$VM_NAME" --storagectl "IDE" --port 0 --device 0 \
            --type dvddrive --medium "$(pwd)/$ISO" --forceunmount
        VBoxManage startvm "$VM_NAME"
        echo "Serial log: build/vbox-serial.log"
        ;;
    *)
        echo "Unknown target: $TARGET (expected qemu, qemu-debug, or vbox)"
        exit 1
        ;;
esac
