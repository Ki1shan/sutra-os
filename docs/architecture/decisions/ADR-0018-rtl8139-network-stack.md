# ADR-0018: RTL8139 NIC + Minimal Network Stack — Polled, `-netdev user`, ARP + IPv4/ICMP echo over Ethernet (v0.5 G-F)

## Status
Implemented, host-verified (**new pure-logic suites `test_pci` 20/20, `test_net`
43/43, `test_rtl8139` 16/16, plus `test_pmm` extended to 47/47; 20 host suites,
0 failures**), and **VERIFIED IN REAL QEMU (2026-08-26): with an RTL8139 on the
`-netdev user` (SLIRP) backend, the kernel bound the card (10EC:8139), read its
MAC (`52:54:00:12:34:56`), broadcast an ARP "who-has 10.0.2.2", received the
gateway's reply and LEARNED its MAC (`52:55:0a:00:02:02`) from that reply, then
sent an ICMP echo request (a real ping) to 10.0.2.2 and received the echo reply
with a matching identifier/sequence and its 32-byte payload echoed back intact.
An independent packet capture of the virtual wire (`filter-dump`) confirms all
four frames — ARP request/reply and ICMP echo request/reply — physically crossed
the wire with source MACs matching what the kernel printed and the ping payload
returned byte-for-byte.** See "Real QEMU evidence" and "Verification status" for
the exact evidence and its precise boundary (QEMU/TCG + SLIRP confirmed; real
hardware, VirtualBox, and IRQ-driven operation still UNVERIFIED / deferred).

This ADR covers **both halves of G-F**: **Part A** (bring the NIC up + Ethernet
framing + ARP — the proof the card can transmit and receive at all) and **Part B**
(IPv4 + ICMP echo + the internet checksum — the proof a routable packet can be
built, sent, and validated on the way back). Part B sits directly on top of Part
A's driver; the net layer (`net.h`) stayed hardware-independent so Part B added
only pure, host-tested protocol logic and a few lines of self-test wiring — the
driver was not re-litigated. Part B's specific decisions are in Decision §6.

## Context
v0.5's networking sub-stage (G-F) needs the kernel to put a real Ethernet frame
on a wire and get one back — the substrate every later network capability (IP,
ICMP, and eventually sockets/DNS) sits on. The question is *which* NIC to
implement first, out of a wide space: RTL8139 vs Intel e1000 vs virtio-net;
port-I/O registers vs MMIO BARs; polled vs IRQ-driven. As with storage (ADR-0014),
a development-first OS at this stage needs a *correct, dependency-minimal* way to
move a frame before it needs a *fast* one — and one whose correctness this
kernel's current runtime can actually prove.

The same two hard constraints that shaped the ATA decision (ADR-0014) apply
unchanged:
- **The only runtime window G-F can use is the interrupts-masked boot window**
  (before `run_preemption_demo()`'s `sti`), exactly where `device_selftest`, the
  storage self-test, and the VMM/usermode/IPC self-tests already run. A driver
  that *requires* an interrupt to make progress could not be exercised there.
- **No line is unmasked without a handler** (pic.h's standing safety rule). An
  IRQ-driven NIC would have to unmask a device line (IRQ11 for QEMU's rtl8139)
  and add a handler purely to service reception the CPU can equally observe by
  polling ISR/CMD — cost with no benefit at this stage.

One new capability G-F needs that G-C did not: a NIC bus-masters into memory, so
the driver must hand the card **physically contiguous, <4 GiB** DMA buffers and
then dereference them through their HHDM alias (the same physical/virtual split
`thread.c` and `fat.c` observe). The PMM previously only vended single frames.

## Decision
Implement the **smallest NIC + stack that is provably correct in the masked boot
window against QEMU's SLIRP gateway**: an **RTL8139 (PCI 10EC:8139), fully
polled**, driving **Ethernet framing + ARP** over QEMU **`-netdev user`**. Each
piece is a deliberate scoping choice:

### 1. RTL8139, not e1000 / virtio-net
The RTL8139 is the one NIC whose register model needs *nothing this kernel does
not already have or trivially add*:
- **Its registers live behind an I/O-port BAR (BAR0), not MMIO.** The driver
  reaches them with the `inb/outb/inw/outw/inl/outl` already in `io.h` — no BAR
  has to be mapped through the VMM before the card is even usable. (e1000 and
  virtio-net are MMIO-first.)
- **Reception is a single linear ring** (`RBSTART` + a 4-byte-header packet
  stream) with a hardware "wrap into overrun slack" mode (`RCR.WRAP`), so a
  received frame is always contiguous and a plain bounded copy reads it — no
  descriptor-ring bookkeeping. Transmission is 4 fixed descriptors
  (`TSAD`/`TSD`), each a "write physical address, write length, poll TOK" step.
- **It is the best-documented card for OS bring-up**, which matters because the
  register/init sequence is proven empirically here, not assumed.

virtio-net would be smaller *on paper* but assumes a virtio transport layer
(virtqueues, feature negotiation, MMIO/PCI-cap discovery) this kernel has no
other reason to build yet; e1000 is the realistic "next NIC" but is a larger
MMIO + descriptor-ring surface. The net layer (`net.h`) is hardware-independent
(Decision §4), so a second NIC can be added later behind the same frame
build/parse code (rule 6) — the driver is the replaceable part, the protocol
logic is not.

### 2. Polled, not IRQ-driven
The driver polls `CMD.RXBUFE` / the RX header for reception and `TSD.TOK` for
transmit completion, with bounded spins — never sleeping on IRQ11. This is what
lets `net_selftest()` run in the masked boot window with zero risk of an
unhandled interrupt, and it honors "no line unmasked without a handler" (we add
no IRQ line, so the boot's fault profile is untouched). The cost (a busy-wait) is
irrelevant for a boot-time self-test. A real IRQ-driven, scheduler-blocking
receive path is the natural companion of the v0.6 scheduler-blocking work — the
same place the keyboard's blocking read (G-B) and a blocking disk wait (G-C) were
deferred to — and is explicitly deferred there.

### 3. A new PMM primitive for contiguous DMA (root-cause, rule 7)
Rather than hack around the single-frame allocator, the PMM gained
`physical_pages_alloc_contiguous(n)` / `physical_pages_free_contiguous(ptr, n)`:
a first-fit scan of the frame bitmap for a run of `n` consecutive free frames,
returning the first frame's **physical** address (always <4 GiB, because the PMM
only tracks <4 GiB — so the 32-bit `RBSTART`/`TSAD` writes never truncate). The
RX ring is backed by **3 contiguous pages** (12 KiB — an 8 KiB usable ring plus
ample WRAP overrun slack); the 4 TX slots by **2 contiguous pages** (4 × 2 KiB).
This is pure bitmap logic, host-tested including a fragmentation case (a run of
`n` must not span a reserved gap).

### 4. Pure/mechanism split (rule 3), no implicit `mem*` (nm-clean)
The hardware-independent logic lives inline in headers and is host-tested with no
port I/O or DMA:
- `pci.h`: the CONFIG_ADDRESS dword layout, vendor/device/header-type field
  extraction, BAR I/O-vs-memory decoding (`test_pci`, 20/20).
- `net.h`: Ethernet header build/read, ARP request build and ARP-reply parse/
  validate, big-endian field helpers, IPv4 packing (`test_net`, 19/19, against
  a hand-computed 42-byte frame fixture).
- `rtl8139.h`: the 4-byte RX packet-header decode and the ring read-pointer /
  CAPR advance arithmetic — the fiddly, easy-to-get-wrong part, host-tested
  including the ring wrap (`test_rtl8139`, 16/16).

The privileged mechanism (`pci.c` config-space I/O; `rtl8139.c` reset, MAC read,
polled TX, polled RX off the ring) is proven only in QEMU. All byte movement in
`rtl8139.c` and `net.h` uses explicit `volatile` byte loops (`rtl_copy`/
`rtl_zero`, `net_mac_copy`), never a lowerable array copy, so `-O2` emits no
implicit `memcpy`/`memset` — `nm build/kernel.elf` stays clean (the same
discipline as `fat_copy`/`ipc_copy`/`vfs_copy`).

### 5. `-netdev user` (SLIRP) + an ARP round-trip, verified by an independent pcap
`net_selftest()` (kernel_main.c) reads the card MAC, broadcasts an ARP request
for the SLIRP gateway (`10.0.2.2`) from the statically-assigned guest address
(`10.0.2.15` — no DHCP, rule 5), polls the RX ring for the reply, and **learns
the gateway MAC from the reply — it is never hardcoded**. The integration
harness (`tests/integration/net_test.py`) attaches
`filter-dump,...,file=/tmp/net.pcap` to the same netdev and then parses that
capture *independently* (classic-pcap headers via `struct` only) to confirm the
exact frames physically crossed the wire: a real ARP **request** for 10.0.2.2
whose source MAC equals the MAC the kernel printed, and a real ARP **reply** from
10.0.2.2 whose sender MAC equals the gateway MAC the kernel printed. This is the
non-vacuous half of the gate (rule 1/3): the kernel reports the round trip; the
pcap proves those bytes were on the wire and ties them to the kernel's own
serial claims — evidence the kernel cannot fake. (Attaching an explicit
`-device rtl8139` also suppresses QEMU's default e1000, so the guest sees exactly
one NIC and it is the card under test.)

### 6. Part B — IPv4 + ICMP echo on top of the same driver (rule 6/7)
Part B proves the NIC can carry a *routable* packet, not just a link-layer ARP,
by pinging the SLIRP gateway. It added **only pure protocol logic** to `net.h`
and a second phase to `net_selftest()` — no driver change — which is exactly the
seam Decision §4 was built for:
- **The internet checksum (RFC 1071)** — one 16-bit one's-complement routine
  (`net_checksum`) shared by IPv4 (header only) and ICMP (whole message). It is
  endianness-consistent: computed over big-endian words and stored big-endian, a
  correct frame re-sums to 0, so `net_checksum(buf,len)==0` is the validity test
  and `net_checksum(buf_field_zeroed,len)` is the value to store. Host-tested
  against the canonical worked IPv4 vector (stored field `0xB861`), the odd-length
  case, and a corruption case.
- **IPv4 (20-byte header, no options)** — `net_build_ipv4_header` /
  `net_parse_ipv4` (version/IHL 0x45, protocol, header checksum, src/dst,
  total-length bound). The parser uses the total-length field as authoritative,
  so trailing Ethernet padding on a short reply is never mistaken for payload.
- **ICMP echo** — `net_build_icmp_echo` / `net_parse_icmp_echo_reply` (type/code,
  whole-message checksum, identifier, sequence). `net_selftest()` sends
  id `0xB0DD` seq 1 with a fixed 32-byte payload to the **learned** gateway MAC,
  then validates the reply layer-by-layer and confirms the payload echoed back
  byte-for-byte.
- **Pinging the gateway (10.0.2.2), not an external host** — SLIRP answers echo
  requests addressed to the gateway *locally*, echoing id/seq/payload verbatim, so
  the strict id/seq/payload equality checks are exact rather than best-effort.
  Reaching a host beyond SLIRP would depend on the developer's outbound network
  and QEMU's ICMP forwarding (which may rewrite the id), and is out of scope for a
  self-test that must be deterministic (rule 1/3). The independent pcap
  cross-check (Decision §5) extends unchanged to the two ICMP frames.

## Real QEMU evidence (2026-08-26)
Headless boot, `-accel tcg`, `-cdrom build/buddy-os.iso -netdev user,id=n0
-device rtl8139,netdev=n0 -object filter-dump,id=dump0,netdev=n0,file=/tmp/net.pcap
-serial file:… -d int -D … -no-reboot -no-shutdown -m 256M`. Built with host
`gcc`/`ld` as the freestanding toolchain (the standing ADR-0004 deviation).

**The self-test verdict (serial):**
```
[net] ===== v0.5 G-F networking self-test (Ethernet + ARP + ICMP echo) =====
[net] RTL8139 up: MAC=52:54:00:12:34:56
[net] TX ARP request: who-has 10.0.2.2 tell 10.0.2.15 (42 bytes)
[net] RX ARP reply: 10.0.2.2 is-at 52:55:0a:00:02:02
[net] TX ICMP echo request: ping 10.0.2.2 (id=0xb0dd seq=1, 32-byte payload)
[net] RX ICMP echo reply: 10.0.2.2 id=0xb0dd seq=1 (32-byte payload echoed intact)
[net] v0.5 G-F networking self-test: PASS
[net] ===== end G-F networking self-test =====
```

**The unfakeable, out-of-band confirmations (harness):**
```
[harness] kernel bound RTL8139, MAC=52:54:00:12:34:56
[harness] kernel learned gateway 10.0.2.2 is-at 52:55:0a:00:02:02
[harness] kernel received an ICMP echo reply from 10.0.2.2 (id/seq matched, payload echoed intact)
[harness] captured 4 frames on the virtual wire
[harness] pcap: guest 52:54:00:12:34:56 really sent ARP who-has 10.0.2.2 (matches kernel MAC)
[harness] pcap: 10.0.2.2 really replied is-at 52:55:0a:00:02:02 (matches kernel-learned gateway MAC)
[harness] pcap: guest 52:54:00:12:34:56 really sent an ICMP echo request to 10.0.2.2 (id=0xb0dd seq=1, 32-byte payload)
[harness] pcap: 10.0.2.2 really replied to the ping (id=0xb0dd seq=1, payload echoed back byte-for-byte)
[harness] -d int trace: 5x#PF, 2xsyscall, 0x#GP/#UD/#DF — net added no faults
PASS: RTL8139 ARP + ICMP-echo round-trips verified end-to-end in QEMU (serial + independent pcap)
```
- **The NIC really bound and its MAC was read from hardware:** the MAC on serial
  is QEMU's rtl8139 default `52:54:00:12:34:56`, read from IDR0..5 over the I/O
  BAR the driver decoded from PCI config space.
- **A real ARP request left the guest:** the pcap's request frame carries source
  MAC == the kernel-printed MAC and target IP 10.0.2.2 — the driver's polled TX
  put those exact bytes on the wire.
- **A real reply came back and the gateway MAC was learned, not assumed:** the
  pcap's reply frame is from 10.0.2.2 with sender MAC `52:55:0a:00:02:02`, the
  same MAC the kernel printed after *parsing* the received frame.
- **A real ping crossed the wire and came back valid:** the pcap holds an ICMP
  echo *request* (type 8) from 10.0.2.15 to 10.0.2.2 with source MAC == the kernel
  MAC, and an echo *reply* (type 0) from 10.0.2.2 to 10.0.2.15 with the same
  identifier `0xb0dd` / sequence 1 and the identical 32-byte payload — validated
  by the kernel's own IPv4 + ICMP checksum and id/seq checks *and* re-derived
  independently by the harness from the capture.
- **No faults introduced:** the polled net phase (ARP and ICMP alike) is pure
  port I/O + DMA; the `-d int` trace shows the pre-existing 5×#PF / 2×syscall
  profile and **0** #GP/#UD/#DF.

**SKIP path + full storage regression (no rtl8139 attached):** every storage
integration test (`ata_pio_test`, `fat_read_test`, `fat_write_test`, `vfs_test`)
still PASSES with the **unchanged 5×#PF / 2×syscall / 0 #GP·#UD·#DF** profile. On
those boots QEMU supplies its default e1000 (8086:100e), which
`pci_find_device(0x10EC, 0x8139)` does not match, so `rtl8139_init()` returns -1
and `net_selftest()` prints `[net] no RTL8139 (10EC:8139) on the PCI bus — SKIP`
and returns — adding nothing to the fault profile.

**Build (rules 2, 3, 8):** clean freestanding build via `CC=gcc LD=gcc`, 0
warnings besides the benign `.note.gnu.build-id`. `nm build/kernel.elf`: no
implicit `memcpy`/`memset`/`memmove`/`memcmp`, no undefined symbols;
`physical_pages_alloc_contiguous`, `pci_find_device`/`pci_config_read32`,
`rtl8139_init`/`rtl8139_transmit`/`rtl8139_poll_receive` present. Host suite:
**20 suites, 0 failures**, including the new `test_pci` (20/20), `test_net`
(43/43 — Ethernet/ARP plus the Part B checksum, IPv4 and ICMP-echo cases),
`test_rtl8139` (16/16) and the extended `test_pmm` (47/47, +16
contiguous-allocation checks incl. a fragmentation case).

## Verification status
**Verified in real QEMU/TCG + SLIRP (2026-08-26):** PCI discovery of the RTL8139,
I/O-BAR decode, software reset, MAC read, contiguous DMA-buffer allocation,
polled transmit and polled receive off the RX ring, ARP parse + gateway-MAC
learning, **the full IPv4 + ICMP echo round trip (build an IPv4/ICMP echo request
to the learned gateway MAC, transmit, receive the echo reply, and validate the
IPv4 header checksum, the ICMP checksum, the identifier/sequence, and the
byte-for-byte payload)**, the independent pcap corroboration of all four frames
(ARP request/reply and ICMP echo request/reply), the no-NIC SKIP path, the
unchanged fault profile, and the full storage-suite regression.

**STILL NOT verified (honest remaining boundary):**
- **VirtualBox / bare-metal / KVM** — never run there; QEMU/SLIRP success does not
  transitively prove them (same standing boundary as ADR-0012/0013/0014).
- **Real RTL8139 hardware timing quirks** — QEMU's model is forgiving; a physical
  card's reset timing, FIFO thresholds, and error semantics are UNVERIFIED.
- **IRQ-driven / scheduler-blocking receive** — deferred by design (Decision §2);
  reception is poll-only, single-threaded, in the masked window. No concurrent or
  preemptive access is claimed, and no locking exists for one.
- **Anything beyond one ARP exchange + one ICMP echo** — RX-ring wrap under
  sustained traffic, TX descriptor round-robin under load, frames near the MTU,
  fragmented IP, and multi-packet bursts are implemented (or, for fragmentation,
  explicitly out of scope) but exercised here only by the 42-byte ARP pair and a
  single 74-byte ping and its reply.
- **Any transport above ICMP** — TCP, UDP, DHCP, DNS, and sockets are not
  implemented; only ARP, IPv4, and ICMP echo exist.
- **Real-network reachability** — only QEMU's synthetic SLIRP gateway (10.0.2.2)
  is proven; nothing has traversed a physical network, and pinging a host *beyond*
  SLIRP (which may rewrite the ICMP id) is untested.

Per project policy each item above is marked UNVERIFIED / deferred rather than
assumed. G-F's requirement — *the kernel can bring up a NIC and complete a real
Ethernet/ARP exchange (Part A) and a real IPv4/ICMP echo round trip (Part B),
proven against emulated hardware and an independent capture of the wire* — IS met
and verified in QEMU; the boundary above is what "verified in QEMU" specifically
does and does not cover.

## Alternatives considered
- **Intel e1000 as the first NIC:** rejected for Part A — its registers and RX/TX
  descriptor rings are MMIO-first, requiring a BAR to be mapped through the VMM
  and more ring bookkeeping before a single frame moves. It is the realistic
  *second* NIC; the hardware-independent `net.h` keeps the seam so it can be
  added under the same ARP/IP code (rule 6).
- **virtio-net:** rejected as the first mechanism — smaller register surface on
  paper, but it presupposes a virtio transport (virtqueues, feature negotiation,
  PCI-capability discovery) this kernel has no other reason to build yet, and it
  proves nothing about talking to *hardware-shaped* devices.
- **IRQ11-driven reception:** rejected for G-F — it would unmask a device line and
  add a handler to service reception that `RXBUFE`/ISR polling already observes,
  and could not run in the masked boot window. The natural home for a blocking
  receive is the v0.6 scheduler-blocking work.
- **DHCP instead of a static 10.0.2.15:** rejected for now (rule 5) — a static
  address is sufficient to ARP the gateway and (in Part B) ping it; DHCP is a
  UDP/BOOTP exchange that adds protocol surface with no bearing on proving the
  NIC works. SLIRP's fixed topology (documented) makes the static address safe.
- **Trusting only the kernel's serial "PASS" (no pcap):** rejected — serial alone
  cannot distinguish "a frame really crossed the wire" from "the kernel printed a
  string." The out-of-band `filter-dump` capture, parsed independently and tied
  back to the kernel-printed MACs, is what makes the round-trip claim non-vacuous
  (rule 1) — the network analogue of ADR-0014's raw-image on-disk check.
