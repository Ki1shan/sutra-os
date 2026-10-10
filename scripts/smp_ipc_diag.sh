#!/bin/bash
# Diagnostic: run the OFFICIAL SMP IPC image (-smp 4) with a long wall-clock to
# distinguish pure TCG slowness from a real cross-core IPC-wake bug. Not a test
# rewrite — same image, same qemu flags as v0.8_smp_test.py; only the wait is longer.
set -u
cd "/mnt/c/My projects/SUTRA-OS-V0.8-Clean/Buddy-OS-v0.5-complete" || exit 2
ISO=build/buddy-os.iso
SER=/tmp/serial_smp_diag.log
IMG=/tmp/fat_smp_diag.img
rm -f "$SER" "$IMG"
python3 tests/integration/make_fat_image.py "$IMG" 16 --scratch || exit 2
mcopy -i "$IMG" -o user/ipc_init.elf ::/INIT.ELF  || exit 2
mcopy -i "$IMG" -o user/ipc_recv.elf ::/CHILD.ELF || exit 2

qemu-system-x86_64 -cdrom "$ISO" -boot d \
  -drive file="$IMG",if=ide,index=0,format=raw \
  -serial file:"$SER" -accel tcg -display none \
  -smp 4 -no-reboot -no-shutdown -m 256M >/dev/null 2>&1 &
QPID=$!

DEADLINE=$((SECONDS+540))
FOUND=""
while [ $SECONDS -lt $DEADLINE ]; do
  if [ -f "$SER" ] && tr -d '\0' < "$SER" | grep -qE 'IPC-BLOCK-RESUME (OK|FAIL)'; then
    FOUND="$SECONDS"
    break
  fi
  kill -0 $QPID 2>/dev/null || { FOUND="qemu-exited@$SECONDS"; break; }
  sleep 3
done
kill $QPID 2>/dev/null; wait $QPID 2>/dev/null

echo "=== elapsed-to-marker: ${FOUND:-NONE (hit ${DEADLINE}s deadline)} ==="
S=$(tr -d '\0' < "$SER" 2>/dev/null)
echo "--- Discovered/online ---";   echo "$S" | grep -E 'Discovered [0-9]+ total CPUs' || echo "(none)"
echo "--- resume verdict ---";      echo "$S" | grep -E 'IPC-BLOCK-RESUME (OK|FAIL)' || echo "(no resume marker)"
echo "--- ipc ordering markers ---";echo "$S" | grep -E '\[ipc-init\]|receiver|MATCH|MISMATCH|WOKE' | tail -20
echo "--- hard faults? ---";        echo "$S" | grep -iE 'PANIC|triple fault|double fault|general protection|\[FAULT\]' || echo "(none)"
echo "--- serial tail ---";         echo "$S" | tail -15
