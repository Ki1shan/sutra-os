#!/bin/bash
# Probe the ring-3 IPC block/resume round-trip at a given CPU count.
# Usage: ipc_ncpu_probe.sh <ncpu> <deadline_secs>
# Reuses the already-built /tmp/fat_smp_diag.img (ipc_init->INIT, ipc_recv->CHILD).
set -u
cd "/mnt/c/My projects/SUTRA-OS-V0.8-Clean/Buddy-OS-v0.5-complete" || exit 2
NCPU="${1:-1}"; DL="${2:-150}"
ISO=build/buddy-os.iso
IMG=/tmp/fat_smp_diag.img
SER="/tmp/serial_ipc_ncpu${NCPU}.log"
rm -f "$SER"
[ -f "$IMG" ] || { python3 tests/integration/make_fat_image.py "$IMG" 16 --scratch && \
  mcopy -i "$IMG" -o user/ipc_init.elf ::/INIT.ELF && \
  mcopy -i "$IMG" -o user/ipc_recv.elf ::/CHILD.ELF; } || exit 2

qemu-system-x86_64 -cdrom "$ISO" -boot d \
  -drive file="$IMG",if=ide,index=0,format=raw \
  -serial file:"$SER" -accel tcg -display none \
  -smp "$NCPU" -no-reboot -no-shutdown -m 256M >/dev/null 2>&1 &
QPID=$!
D=$((SECONDS+DL)); F=""
while [ $SECONDS -lt $D ]; do
  if [ -f "$SER" ] && tr -d '\0' < "$SER" | grep -qE 'IPC-BLOCK-RESUME (OK|FAIL)'; then F="$SECONDS"; break; fi
  kill -0 $QPID 2>/dev/null || { F="qemu-exited@$SECONDS"; break; }
  sleep 2
done
kill $QPID 2>/dev/null; wait $QPID 2>/dev/null
S=$(tr -d '\0' < "$SER" 2>/dev/null)
echo "=== -smp $NCPU : elapsed-to-marker = ${F:-NONE (hit ${DL}s)} ==="
echo "--- resume verdict ---"; echo "$S" | grep -E 'IPC-BLOCK-RESUME (OK|FAIL)' || echo "(none)"
echo "--- ipc-init / reap tail ---"; echo "$S" | grep -E '\[ipc-init\]|reaped|status=|WOKE|MATCH' | tail -12
echo "--- last 6 serial lines ---"; echo "$S" | tail -6
