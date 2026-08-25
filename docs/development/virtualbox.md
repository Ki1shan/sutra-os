# VirtualBox Acceptance Testing

## Status
Documented and scriptable (`scripts/run.sh --target vbox` automates VM
creation below), but **not yet actually run** — no VirtualBox in the
environment that wrote this. See `v0.1-implementation-status.md`.

## VM configuration (v0.1)
- Type/version: Other/Unknown, 64-bit.
- Firmware: BIOS (not EFI) — matches the v0.1 BIOS-first decision (ADR-0001).
- Boot medium: `build/buddy-os.iso` attached as a virtual optical drive.
- Serial port: COM1 enabled, mode "Raw File" or "Host Pipe", so serial
  output can be captured and diffed against the QEMU run.
- No networking, no additional storage — nothing beyond what boot + console
  output needs.

## Procedure
1. Build the ISO (`make iso`).
2. Attach it to the VM's virtual optical drive (or recreate the VM's storage
   config via `VBoxManage` script — see `scripts/run.sh --target vbox`).
3. Start the VM.
4. Confirm on-screen output shows:
   ```
   BUDDY KERNEL v0.1
   Boot successful.
   ```
5. Confirm the captured serial log shows the equivalent message.
6. Confirm the VM does not reboot/triple-fault — it should sit halted.
7. Shut down the VM (`VBoxManage controlvm <name> poweroff`).

## Relationship to QEMU testing
VirtualBox is the acceptance gate, not the debug environment. Diagnosing a
failure that reproduces in VirtualBox should first be attempted by
reproducing it in QEMU (faster iteration, GDB available); `VBoxManage
debugvm` is the fallback only for failures specific to VirtualBox's
emulation. See ADR-0003.
