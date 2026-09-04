
### V0.7 Modern Architecture Troubleshooting

**Bug:** LAPIC_TIMER Initialization and Preemption
**Symptom:** INIT.ELF fails to spawn from FAT16 disk when QEMU was configured with -machine q35.
**Cause:** The legacy ATA IDE controllers (0x1F0) are not present in the Q35 machine type, shifting to AHCI instead. Buddy OS currently implements legacy IDE polling and relies on the default PC (i440fx) topology for the root disk.
**Fix:** Removed -machine q35 from the validation arguments and allowed the default pc architecture (which represents hardware running in legacy IDE/SATA compatibility mode). The FAT disk initialized perfectly and INIT.ELF spawned.

**Bug:** lapic.c and ioapic.c Build Failures
**Symptom:** multiple definition or undefined reference during compilation.
**Cause:** We initially attempted to use extern uint64_t HIGHER_HALF_OFFSET which wasn't exported as a symbol. 
**Fix:** Explicitly redefined #define HIGHER_HALF_OFFSET 0xffff800000000000ULL inside the APIC components to consistently enforce the Higher Half Direct Map address spacing, bypassing linker symbol scoping issues.
