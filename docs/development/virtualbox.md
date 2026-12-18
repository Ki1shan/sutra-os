# VirtualBox Acceptance and Public ISO Setup

VirtualBox is a supported VM target for the virtualization preview. The
release Chat/Terminal matrix uses a 64-bit `Other` guest, BIOS firmware, four
virtual CPUs, an IDE-attached ISO and 1536 MiB model disk, with 4096 MiB as the
primary resident profile and 6144 MiB as the RAM comparison profile. The guest's
network driver is selected from PCI discovery; do not substitute an RTL8139
adapter in VirtualBox.

## Automated setup

Build the artifact first:

```sh
make test
make iso build/disk.img
scripts/run.sh --target vbox
```

The model launcher creates or reuses a per-firmware VM, configures COM1 to
`build/sutra-os-model-{bios,uefi}-serial.log`, attaches the ISO and model disk,
and starts the machine headlessly. It checks the target compiler, NASM, mtools,
and `VBoxManage` before building. On Windows hosts, use `VBoxManage.exe` on
`PATH`.

```sh
scripts/run_model.sh vbox-bios --check
scripts/run_model.sh vbox-bios --prepare-only
scripts/run_model.sh vbox-bios
python3 tests/integration/production_inference_acceptance_test.py --target virtualbox-bios
```
Repeat with `vbox-uefi`/`virtualbox-uefi`; firmware results are independent.
Missing prerequisites are reported as `UNAVAILABLE`, not as failed inference.

### 4-vCPU RAM comparison

Run the same real Chat-and-Terminal probe twice. Keep the vCPU count, firmware,
model package, prompts, and build inputs fixed; change only guest RAM. Separate
VM and disk names keep each result reproducible and prevent one profile from
reusing the other profile's VirtualBox disk.

```sh
export SUTRA_APPROVAL_KEY_HEX="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
export SUTRA_MODEL_CPUS=4
export SUTRA_MODEL_INIT_ELF=user/ai_chat_probe.elf

for RAM in 4096 6144; do
    export SUTRA_MODEL_RAM_MB="$RAM"
    export SUTRA_MODEL_VM="sutra-os-model-bios-4c-${RAM}m"
    export SUTRA_MODEL_DISK="build/model-disk-bios-4c-${RAM}m.img"
    export SUTRA_MODEL_SERIAL="build/sutra-os-model-bios-4c-${RAM}m-serial.log"
    scripts/run_model.sh vbox-bios --prepare-only
    python3 tests/integration/production_chat_ipc_acceptance_test.py \
        --timeout 1200 --stall-timeout 600
done
```

Each passing run prints the exact profile and host wall time for the Chat and
Terminal replies. Record those values before comparing throughput:

| RAM | vCPUs | Chat reply | Terminal reply | Result |
|---:|---:|---:|---:|---|
| 4096 MiB | 4 | 49.2 s | 69.3 s | PASS |
| 6144 MiB | 4 | 53.4 s | 73.4 s | PASS on clean repeat |

The 4096 MiB profile is the minimum full-resident configuration. The 6144 MiB
run tests whether additional headroom changes stability or host wall time; it
must not be presented as faster until repeated runs establish stable behavior.
One 6144 MiB run stalled during the first Terminal decode layer for 600 seconds;
the passing repeat is recorded above, and the stall remains a stability item.

The production inference acceptance script performs the VirtualBox launch and
COM1 serial/package check only. Native generated-token acceptance requires the
QEMU COM2 socket transport; VirtualBox's configured COM1 file is intentionally
not treated as a native request channel. Consequently a VirtualBox run that
boots correctly reports native streaming as `UNAVAILABLE`, never as a pass.

For a manual VM, use:

| Setting | Value |
| --- | --- |
| Type/version | Other / Other 64-bit |
| Firmware | BIOS or EFI |
| Memory/CPU | 4096 MiB / 4 CPU primary; 6144 MiB / 4 CPU comparison |
| Optical drive | `build/buddy-os.iso` |
| Runtime disk | `build/disk.img` converted to VDI |
| Serial | COM1, `0x3F8`, IRQ 4, file output |
| Network | PCnet-FAST III (`Am79C970A`), NAT |
| Pointing/keyboard | PS/2 defaults |

## Acceptance evidence

The serial log must contain `INIT DONE`, AI service startup, and the network
self-test marker. A positive network run must also show DHCP lease acquisition,
an ARP reply from the NAT gateway, and an ICMP echo reply. The strict harness
is:

```sh
python3 tests/integration/phase7_network_test.py --virtualbox
```

Normal desktop boots request `/AI_SVC.ELF` from `INIT.ELF`; look for
`[ai-init] AI-SERVICE STARTED` followed by the service's
`[ai-svc] startup` marker. If a model disk is attached, the service performs
the bounded `/MODEL.BF1`/`/MODEL.IDX` package probe at boot and reports an
explicit missing-package diagnostic otherwise. This probe is metadata/tensor
validation only: it is not production Qwen inference. Use
`scripts/run_model.sh vbox-bios` or `vbox-uefi` to attach the model disk.

The service starts automatically; there is no in-guest model start button.
The desktop's Chat window receives a boot-time ready/unavailable message, and
the top-bar Sutra icon shows an unread dot until Chat is opened. When the model
and tokenizer are available, the resident service also analyzes observed
capability denials and nonzero process exits and may post a concise
model-generated notice. Screen context in this build is limited to framebuffer
change geometry and kernel events; it does not include screenshot pixels or OCR.

The harness stores serial and packet-trace evidence under
`build/phase7-network/`. BIOS and UEFI must be tested independently; a result
from one firmware mode does not prove the other.

## Lifecycle behavior

Reset/reboot and controlled VirtualBox power-off are supported. The current
guest does not implement a complete ACPI shutdown path, so
`acpipowerbutton` is not an acceptance criterion. Use controlled power-off
after collecting the serial log, and do not treat that limitation as a clean
guest shutdown.

The AI service emits a deterministic `shutdown reason=... status=...` marker
when its bounded session ends (including host cancellation). This is a
process-lifecycle marker, not an ACPI guest-shutdown implementation.

## Troubleshooting

- If no lease is acquired, confirm the adapter model is PCnet and the cable is
  connected; VirtualBox 7.2 does not expose the QEMU RTL8139 model.
- If storage is absent, attach the runtime disk as an IDE hard disk and ensure
  the ISO remains the first boot device.
- If the serial log is empty, enable COM1 and use file mode rather than a GUI
  terminal.
- Long names and nested paths are intentionally bounded by the current FAT16
  and VFS release contract.

VirtualBox is an acceptance target, not a bare-metal guarantee. Diagnose
cross-platform failures in QEMU first, then reproduce them with
`VBoxManage`/the acceptance harness.
