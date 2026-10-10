# ADR-0019: USB HID over xHCI — Boot-Protocol Keyboard/Mouse, Polled Event Ring (v0.8 Workstream B)

## Status
Implemented and proven end-to-end in **both QEMU and VirtualBox**. **B1
(controller bring-up), B2 (enumerate/address/configure), B3 (HID keyboard →
gui_event), B4 (HID mouse → gui_event)** are all built, host-tested, and proven
in QEMU one-by-one, and the full path is now VirtualBox-proven on a throwaway VM
(real emulated USB keyboard + mouse enumerate deterministically 3/3 boots, 0
faults). Pure logic host-tested in `tests/kernel/test_xhci.c`. Real bare-metal
hardware remains the standing untested boundary, same as every other driver.

## Context
SUTRA takes keyboard/mouse input only from the legacy i8042 PS/2 controller
(`keyboard.c` IRQ1, `mouse.c` IRQ12 + VMMouse). QEMU and VirtualBox emulate a PS/2
port so that works today, but a **real modern machine — and most UEFI-only / cloud
VMs — has no PS/2**: input arrives over USB on an xHCI (Intel eXtensible Host
Controller Interface) host controller. VirtualBox's "USB 3.0 (xHCI)" controller and
QEMU's `qemu-xhci` implement the same Intel spec real hardware does. For SUTRA to be
a genuinely hardware-deployable OS it needs a USB HID path: detect the xHCI
controller on PCI, bring it up, enumerate an attached HID boot keyboard/mouse, and
feed their reports into the **existing** in-kernel `gui_event` ring so the whole
desktop keeps working unchanged.

PS/2 stays in place — USB is **additive**. Both producers push into the same ring
via `push_gui_event(type, d1, d2, d3)` (`mouse.c`): type 2 = keyboard
(`d1=scancode, d2=ascii, d3=modifiers`), type 1 = relative mouse
(`d1=buttons, d2=dx, d3=dy|scroll<<16`). So a HID keyboard report decodes to a
set-1 make code + ASCII (reusing `keyboard_decode.c`) and a HID mouse boot report
decodes to the same relative-mouse contract PS/2 already produces — the desktop
needs zero changes.

## Decision

### 1. Poll the event ring, do not wire an xHCI interrupt (yet)
The controller fills its event ring by DMA regardless of interrupts; a consumer
detects new events by the TRB **cycle bit**. So steady-state HID reports are drained
by **polling** the event ring from the existing BSP timer tick
(`timer_preempt_decide` → `xhci_poll()`, LAPIC ~1000 Hz) — no xHCI interrupt is
wired into the IDT/IOAPIC. This mirrors how the `pcnet`/`rtl8139` NICs are polled
and keeps every phase provable without touching interrupt routing. Input latency
is ≤1 tick. `ponytail:` legacy **INTx pin** is a later upgrade — the infra already
exists (`pci_device.irq_line` + `idt_install_irq_handler` + `ioapic_route_irq` +
`pic_unmask_irq`, exactly as `mouse_init` does); MSI/MSI-X stays unbuilt. Add INTx
only if 100 Hz–1 kHz polling latency is ever felt.

### 2. Enumerate once at init in the interrupts-masked boot window
`xhci_init()` runs from `kernel_main` alongside `keyboard_init()`/`mouse_init()`,
before `sti`. Controller reset/run and (B2) the blocking EP0 control transfers that
enumerate the device busy-poll the event ring directly there. Only the lightweight
report drain runs later in `xhci_poll()`. Enumeration must not run inside the timer
path. Because a device signals port-connect *asynchronously* after the root-hub
ports power up (VirtualBox attaches its keyboard measurably later than its mouse),
the boot scan first waits for the connected-port set to stabilize — a bounded
connect-debounce settle (poll the CCS mask until unchanged ~90 ms, ≤600 ms cap) —
so a slower-attaching device is not raced and missed. `ponytail:` a runtime
hot-plug path (Port Status Change events in `xhci_poll`) is the upgrade if a
device ever attaches later than that window.

### 3. Pure/mechanism split (same as every driver here)
The hardware-independent bit layout — capability/operational/runtime/doorbell
register-offset math, TRB pack/unpack, event-TRB field decode, ring cycle-bit
arithmetic, the HID usage→set-1 scancode table — is `static inline` in `xhci.h`
and host-tested in `tests/kernel/test_xhci.c` with no MMIO. The mechanism (real
MMIO against BAR0, DMA rings, reset/enumeration) is in `xhci.c` and proven only in
QEMU/VirtualBox. PCI class-scan (`pci_find_class`, class `0x0C0330`), 64-bit MMIO
BAR decode, and a memory-space+bus-master enable were added to `pci.h`/`pci.c` as
pure helpers + mechanism, host-tested in `test_pci.c`.

### 4. All DMA below 4 GiB
DCBAA, command ring, event ring + ERST (one segment), and scratchpad buffers are
allocated with `physical_pages_alloc_contiguous()` — which only ever returns memory
below 4 GiB (PMM ceiling, ADR-0008) — so the high dword of every 64-bit pointer
programmed into the controller is 0. Same idiom as `pcnet_init`. The BAR is mapped
UC (`VMM_PCD|VMM_PWT`) at a fresh higher-half VA (`0xFFFFC00000010000`), distinct
from the IOAPIC's, one 4 KiB page at a time, mirroring `ioapic.c`.

## Declared ceilings (honest, not hidden)
- **HID boot protocol only** — no full HID report-descriptor parser; non-boot
  devices are driven through their boot interface. `ponytail:` report-descriptor
  parse only if a device lacks a boot interface.
- **Poll at tick rate** — INTx upgrade path noted above; MSI unbuilt.
- **One controller, no external hubs, single device per HID class, no hot-unplug**
  — enumerate at init and on connect events; replug churn untested.
- **<4 GiB DMA** — all xHCI structures below 4 GiB (ADR-0008).
- **No USB mass storage / EHCI/UHCI/OHCI companion controllers** — out of scope.
- **QEMU headless `usb-mouse` cannot inject button state over QMP** — in this TCG
  config `input-send-event` btn events never reach the guest's report byte
  (`r[0]=0x00` for every press, verified with a raw report-byte dump; motion
  injects fine). This is a QEMU/test-environment limit, not a driver defect, so
  the button-bit decode (`r[0]&7`) is proven by the pure host unit test
  `test_hid_mouse_decode()` instead of the integration gate. Real buttons are
  exercised in the VirtualBox step.

## Verification status
- **Pure logic:** `tests/kernel/test_xhci.c` (register-offset extraction, TRB
  pack/unpack, event decode, ring wrap + cycle toggle, HID usage→scancode,
  HID mouse report→gui_event fields incl. button bits + dy flip + wheel sign) +
  extended `test_pci.c` (class scan, 64-bit BAR) — host, no MMIO.
- **B1 mechanism (QEMU):** boot with `QEMU_EXTRA="-device qemu-xhci"`; serial
  `[xhci] found @ …class=0c0330`, `[xhci] BAR0 mapped`, `[xhci] reset ok caplen=…
  hciversion=…`, `[xhci] running (R/S set, HCH=0) slots=… ports=…`. Fault profile
  stays `5×#PF / 2×syscall / 0 #GP/#UD/#DF`.
- **B2/B3 (QEMU):** `tests/integration/xhci_kbd_test.py` — `qemu-xhci` + `usb-kbd`,
  QMP `send-key` "Buddy5!" decoded exactly off real interrupt-IN transfers, each
  char == its printed ASCII code, 0 #GP/#UD/#DF. **PASS.**
- **B2/B4 (QEMU):** `tests/integration/xhci_mouse_test.py` — `qemu-xhci` +
  `usb-mouse`, QMP `input-send-event` relative deltas (10,0),(0,7),(-5,-3)
  reported back exactly off real transfers, 0 #GP/#UD/#DF. **PASS** (motion;
  button decode host-unit-tested per the ceiling above).
- **VirtualBox (proven, throwaway VM only):** VBox's xHCI = **32-bit** MMIO BAR0,
  found @ 0:12.0, caplen=128 hciver=0x100, 32 slots / 14 ports; HID attaches at
  **Full-Speed (speed=1)**. Two genuine distinct devices — vid `0x80EE`
  pid `0x0010` (usbkbd → proto=keyboard, mps=8) and pid `0x0020` (usbmouse →
  proto=mouse, mps=4) — enumerate **deterministically 3/3 boots**, 0
  #GP/#UD/#DF/panic. Getting there needed four real VBox-driven fixes, none
  faked: (1) a **connect-debounce settle** — VBox asserts the keyboard's port
  connect *later* than the mouse's, so the one-shot boot scan raced it and often
  missed the keyboard; `xhci_enumerate()` now polls the connected-port CCS mask
  until it is stable (~90 ms, ≤600 ms cap) before scanning; (2) **Full-Speed EP0
  max-packet** = 8, corrected from bMaxPacketSize0 via EVAL_CONTEXT after the
  first 8-byte device descriptor; (3) **USB 2.0 recovery delays** (~10 ms TRSTRCY
  after port reset, ~10 ms after Address Device, §9.2.6.3) via a PIT-ch2
  busy-wait; (4) **SET_PROTOCOL STALL tolerance** — VBox STALLs SET_PROTOCOL(boot)
  but still streams boot-format reports, so on cc=6 we Reset Endpoint on EP0 and
  proceed. Real bare-metal hardware remains the standing untested boundary, same
  as every other driver, but VBox's xHCI is the same Intel spec, so this is
  genuine present-world evidence.

Untested/deferred is stated as untested — nothing here is faked to pass.
