#!/usr/bin/env bash
# Build a distributable VirtualBox appliance (.ova) from the combined bootable disk.
#
# Usage:
#   scripts/build_ova.sh                 # from build/combined.img
#   SUTRA_OVA_DISK=build/combined-model.img scripts/build_ova.sh   # full model appliance
#
# Produces build/sutra-os.ova. The appliance boots ONE MBR-partitioned disk on IDE:
# LBA0 is a Limine BIOS MBR, and the FAT16 (kernel + INIT + AI service) lives in
# partition 1 (authored by make_fat_image.py --bootable --scratch). No ISO/DVD.
# --scratch is REQUIRED: it lays down the SCRATCH.TAG write-authorization the
# kernel needs before it will persist any user data — without it the imported
# appliance boots read-only and nothing the user saves survives a reboot. Its
# NIC is
# pinned to PCnet-PCI II (Am79C970A = 1022:2000) — the ONE NIC type
# kernel/drivers/pcnet.c binds, so networking works on import (VirtualBox's default
# e1000 has no driver; see net_test.py pcnet gate).
#
# Uses a DEDICATED throwaway VM. It refuses to operate on the real "Sutra OS" VM.
set -euo pipefail
cd "$(dirname "$0")/.."

VM_NAME="${SUTRA_OVA_VM_NAME:-sutra-os-appliance}"
DISK="${SUTRA_OVA_DISK:-build/combined.img}"
OVA="${SUTRA_OVA_OUT:-build/sutra-os.ova}"
RAM_MB="${SUTRA_OVA_RAM_MB:-512}"
# Appliance metadata baked into the OVF.
PRODUCT="${SUTRA_OVA_PRODUCT:-SUTRA OS}"
VENDOR="${SUTRA_OVA_VENDOR:-SUTRA}"
VERSION="${SUTRA_OVA_VERSION:-v0.8}"

# Names/UUIDs that must never be exported/reset/deleted by this script.
PROTECTED_NAMES="Sutra OS"
PROTECTED_UUIDS="7a09a911-06fb-4909-9aa5-1cd61874a048"

die() { echo "ERROR: $*" >&2; exit 2; }

case "$VM_NAME" in
    "Sutra OS") die "refusing to operate on the protected real VM 'Sutra OS'";;
esac

VBOXMANAGE="${VBOXMANAGE:-$(command -v VBoxManage || command -v VBoxManage.exe || true)}"
if [[ -z "$VBOXMANAGE" ]]; then
    for c in "/mnt/c/Program Files/Oracle/VirtualBox/VBoxManage.exe" \
             "/mnt/c/Program Files/VirtualBox/VBoxManage.exe"; do
        [[ -x "$c" ]] && { VBOXMANAGE="$c"; break; }
    done
fi
[[ -n "$VBOXMANAGE" ]] || die "VBoxManage is required"

vbox_path() {
    case "$VBOXMANAGE" in
        *.exe|*.EXE) wslpath -w "$1" | tr -d '\r';;
        *) printf '%s\n' "$1";;
    esac
}

[[ -f "$DISK" ]] || die "$DISK not found — run 'make_fat_image.py <img> 512 --bootable --scratch --clusters=64' first"

# PLACEHOLDER_BODY

VDI="build/${VM_NAME}.vdi"
DISK_PATH="$(vbox_path "$PWD/$DISK")"
VDI_PATH="$(vbox_path "$PWD/$VDI")"
OVA_PATH="$(vbox_path "$PWD/$OVA")"

# If a VM by this name already exists, verify it is NOT a protected UUID, then
# power it off and unregister+delete it for a clean, reproducible export.
if "$VBOXMANAGE" showvminfo "$VM_NAME" >/dev/null 2>&1; then
    UUID="$("$VBOXMANAGE" showvminfo "$VM_NAME" --machinereadable | sed -n 's/^UUID="\([^"]*\)"/\1/p')"
    for p in $PROTECTED_UUIDS; do
        [[ "$UUID" == "$p" ]] && die "VM '$VM_NAME' resolves to protected UUID $p — refusing"
    done
    STATE="$("$VBOXMANAGE" showvminfo "$VM_NAME" --machinereadable | sed -n 's/^VMState="\([^"]*\)"/\1/p')"
    case "$STATE" in
        running|paused|stuck) "$VBOXMANAGE" controlvm "$VM_NAME" poweroff || true; sleep 1;;
        saved) "$VBOXMANAGE" discardstate "$VM_NAME" >/dev/null 2>&1 || true;;
    esac
    "$VBOXMANAGE" unregistervm "$VM_NAME" --delete >/dev/null 2>&1 || true
fi

# Fresh VDI from the raw FAT disk every time (small for the regression disk).
if [[ -f "$VDI" ]]; then
    "$VBOXMANAGE" closemedium disk "$VDI_PATH" --delete >/dev/null 2>&1 || true
    rm -f "$VDI"
fi
"$VBOXMANAGE" convertfromraw "$DISK_PATH" "$VDI_PATH" --format VDI
[[ -f "$VDI" ]] || die "VBoxManage did not create $VDI"

# Build the machine profile: BIOS + IOAPIC, IDE with the combined bootable VDI on
# port0 (primary master — the only device kernel/drivers/ata.c binds), boot from
# disk, and the PCnet-PCI II NIC on NAT. No DVD: the disk is self-booting (Limine
# MBR in LBA0).
#
# Graphics MUST be VBoxVGA + 128 MiB VRAM: kernel/drivers/vbox_hgsmi.c binds only
# the VBoxVGA adapter (80EE:BEEF) for the host-drawn hardware cursor + display
# auto-fit, and hardwires VBOX_VRAM_SIZE=128 MiB (scratch parked at VRAM-128KiB).
# The modern default (VMSVGA / ~16 MiB) makes the driver no-op and mis-places the
# HGSMI scratch — the proven cursor/resize simply would not appear on import.
"$VBOXMANAGE" createvm --name "$VM_NAME" --ostype "Other_64" --register
"$VBOXMANAGE" modifyvm "$VM_NAME" --memory "$RAM_MB" --cpus 1 \
    --firmware bios --ioapic on \
    --graphicscontroller vboxvga --vram 128 --mouse usbtablet \
    --nic1 nat --nictype1 Am79C970A \
    --boot1 disk --boot2 none --boot3 none --boot4 none
"$VBOXMANAGE" storagectl "$VM_NAME" --name "IDE" --add ide
"$VBOXMANAGE" storageattach "$VM_NAME" --storagectl "IDE" --port 0 --device 0 \
    --type hdd --medium "$VDI_PATH"

rm -f "$OVA"
"$VBOXMANAGE" export "$VM_NAME" -o "$OVA_PATH" --options manifest \
    --vsys 0 --product "$PRODUCT" --vendor "$VENDOR" --version "$VERSION"

[[ -f "$OVA" ]] || die "VBoxManage export did not produce $OVA"
echo "OVA: $OVA ($(du -h "$OVA" | awk '{print $1}'))"
echo "NIC pinned to Am79C970A (PCnet-PCI II, 1022:2000) — pcnet.c binds it."

