#ifndef BUDDY_AI_BRIDGE_H
#define BUDDY_AI_BRIDGE_H

/*
 * kernel/drivers/ai_bridge.h — the AI host bridge transport (COM2, 0x2F8).
 *
 * SUTRA's model runs on the host, not in the guest: a 256 MiB VM cannot hold a
 * transformer, and the mandate forbids putting an LLM inside the kernel. So the
 * kernel's entire role in the AI path is this file plus ai_frame.c — move opaque
 * frames between ring 3 and a host process, and nothing else. No parsing, no
 * policy, no model. Ring 3 (/AI_SVC.ELF) owns meaning; the kernel owns bytes.
 *
 * Why a SECOND port. COM1 (0x3F8) is the kernel log, and every integration test
 * in tests/integration/ parses it. Sharing it would interleave binary frames
 * into that log and break them all. COM2 is a separate UART with its own FIFO,
 * so the log stays a log. QEMU attaches it explicitly:
 *   -chardev socket,id=aibr,host=127.0.0.1,port=4555,server=on,wait=off \
 *   -serial stdio -serial chardev:aibr
 *
 * PRESENCE IS DETECTED, NOT ASSUMED. With no second -serial, 0x2F8 is an
 * unbacked ISA port: reads return 0xFF, which makes the line-status register
 * look like "transmitter empty" AND "data ready" forever — a driver that trusts
 * LSR would block-free-spin forever feeding 0xFF bytes into the framer. So
 * ai_bridge_init() probes (scratch-register write/read-back + MCR loopback) and
 * ai_bridge_present() reports the truth. When absent, send/recv fail cleanly and
 * SYS_AI_SEND/RECV return -ENODEV: that is exactly what keeps the existing
 * integration tests green on a one-serial-port QEMU.
 *
 * Polled, not interrupt-driven, and that is deliberate: an IRQ handler would
 * need a lock the framer does not have and would run the framer at interrupt
 * time. Instead ring 3 polls (SYS_AI_RECV) and the framer only ever advances
 * inside a syscall. ponytail: polled + per-call byte budget; move to IRQ + ring
 * buffer if a real model's token stream outpaces the service loop's poll rate.
 */

#include <stdint.h>

/* Probe for the UART and initialise it if present. Safe to call once, early,
 * before any process exists; leaves COM1 untouched. Idempotent. */
void ai_bridge_init(void);

/* 1 if a real UART answered the probe, else 0. */
int ai_bridge_present(void);

/* Transmit len bytes. Returns the number actually written — len on success, or
 * fewer if the UART stopped accepting bytes (a short write is reported, never
 * hidden). Returns -1 if the port is absent. A whole frame goes out under one
 * lock so two CPUs cannot interleave two frames on the wire. */
int32_t ai_bridge_send(const uint8_t *buf, uint32_t len);

/* Non-blocking. Drains whatever bytes the UART has (bounded per call) through
 * the framer. On a complete frame, copies it into out (capacity out_cap) and
 * returns its length. Returns 0 if no frame is ready yet, -1 if the port is
 * absent, -2 if a framed frame does not fit in out_cap (frame dropped). */
int32_t ai_bridge_recv(uint8_t *out, uint32_t out_cap);

/* Diagnostics for the audit log: completed frames, bytes discarded resyncing. */
void ai_bridge_stats(uint32_t *frames, uint32_t *dropped);

#endif /* BUDDY_AI_BRIDGE_H */
