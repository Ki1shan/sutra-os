# Phase 7 network/device validation

The acceptance harness is `tests/integration/phase7_network_test.py`. It is
strict: a missing ISO, executable, serial marker, timeout, malformed capture,
or unexpected exit is a failure (there are no implicit skips). Logs and packet
captures are written under `build/phase7-network/`, not `/tmp`.

## QEMU

Build once, then run:

```text
make phase7-network
make phase7-network-unavailable
```

The positive run starts QEMU with exactly one `-device rtl8139` on a user-mode
network and an independent QEMU filter-dump pcap. It requires all of these:

* the guest discovers PCI `10EC:8139` and prints a valid RTL8139 MAC;
* RTL8139 initialization completes;
* an Ethernet ARP request leaves the guest and a gateway ARP reply is parsed;
* an IPv4 ICMP echo request/reply is exchanged with `10.0.2.2`, including the
  identifier, sequence, checksum and 32-byte payload;
* the kernel G-F network self-test reports `PASS`;
* boot continues to `[kbd] READY`;
* the pcap independently contains the same ARP and ICMP exchanges (not just
  serial claims).

`phase7-network-unavailable` deliberately omits the NIC. It succeeds only when
the kernel explicitly reports `no RTL8139 ... SKIP` and the skipped G-F end
marker, and rejects a false networking `PASS`. This is the documented
no-network behavior, not a silently skipped test.

## VirtualBox

Run `make phase7-network-vbox` on a host with `VBoxManage`. The harness creates
or reuses a BIOS VM, starts it **headless**, captures COM1 to
`build/phase7-network/virtualbox.serial.log`, and checks the same positive
serial markers plus `[kbd] READY`. It also verifies the configured adapter
type from `VBoxManage showvminfo` and independently checks VirtualBox's NIC
trace for ARP request/reply and ICMP echo request/reply frames.

VirtualBox does **not** provide an RTL8139 model. Its legacy `Am79C970A`
(AMD PCnet) adapter is supported by the guest's dedicated PCnet driver
(`1022:2000`) behind the same Ethernet/ARP/ICMP self-test interface. The
VirtualBox gate requires a real PCnet MAC, ARP reply, ICMP echo reply and the
G-F `PASS` marker; it is not an unavailable-network probe.

This phase makes no VMware claim.

## Bounded TCP/DNS transport

The kernel exposes a four-entry, non-blocking TCP transport through
`kernel/net/socket.h`. It uses the active NIC backend and the gateway MAC
learned during the ARP self-test. The transport supports bounded connect,
send, receive, close, retransmission expiry, and DNS A resolution over UDP.
Host tests cover socket capacity and frame construction in
`tests/kernel/test_net_socket.c`, while TCP state/checksum and DNS
encoding/parsing are covered by `tests/kernel/test_net_tcp_dns.c`.

This is not a general userspace socket ABI: no socket syscalls or per-process
descriptor ownership are exposed yet, and no live TCP/DNS acceptance gate is
claimed for QEMU or VirtualBox.
