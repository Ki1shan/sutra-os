# SUTRA OS

A native, AI-powered operating system built from scratch.

## Project Structure
- \kernel/\: Core operating system kernel (VMM, PMM, Scheduling, SMP, IPC, Networking).
- \user/\: User-space applications and libraries (Graphical compositor, AI Observation Layer).
- \	ests/\: Host and QEMU integration testing harnesses.
- \oot/\: Bootloader and EFI configurations.
- \i/\: AI components and future embeddings.

## Building and Running
To build the OS and boot it in QEMU, run:
\\ash
make all iso run
\
## Testing
To run the kernel regression tests:
\\ash
make test
\EOF
