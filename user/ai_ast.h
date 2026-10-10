#ifndef SUTRA_AI_AST_H
#define SUTRA_AI_AST_H

/*
 * user/ai_ast.h — SUTRA canonical AST / wire schema, version 1.
 *
 * The security boundary between an untrusted model and the operating system.
 * Model output crosses into SUTRA only as a frame defined here, and a frame
 * becomes an action only after ai_decode() accepts it AND the tool registry
 * (user/ai_tools.h) accepts its opcode, argument shape, and capabilities.
 *
 * Normative spec: ai/schema/sutra_ast_v1.md.
 *
 * This file and ai_ast.c are PURE: no syscalls, no globals, no allocation, no
 * libc. They compile unchanged for ring-3 SUTRA and for the host test
 * (tests/kernel/test_ai_ast.c), which is the point — the rejection logic is
 * proven on the host before it ever guards a real syscall.
 */

#include <stdint.h>

#define AI_SCHEMA_VER    1u
#define AI_FRAME_MAX     4096u                       /* never spans a page      */
#define AI_HDR_SIZE      20u
#define AI_BODY_MAX      (AI_FRAME_MAX - AI_HDR_SIZE)
#define AI_ARG_MAX       7u                          /* tool policy metadata     */
#define AI_STR_MAX       255u
#define AI_PATH_MAX      255u                        /* == AI_STR_MAX arg buffer; fits kernel 512 staging. ponytail: a 255-char name in root works; a 255-char leaf deep in subdirs exceeds this whole-path cap and is UI/kernel-only */
#define AI_PATH_DEPTH    8u                           /* mirrors kernel FAT_MAX_PATH_DEPTH */

/* Frame kinds (ai/schema/sutra_ast_v1.md §2). No lenient/reserved values. */
#define AI_KIND_HELLO    1u
#define AI_KIND_TOOLS    2u
#define AI_KIND_REQUEST  3u
#define AI_KIND_ACTION   4u
#define AI_KIND_RESULT   5u
#define AI_KIND_ERROR    6u
#define AI_KIND_CANCEL   7u
#define AI_KIND_APPROVAL 8u

/* Argument types (§3). */
#define AI_T_STR         1u
#define AI_T_U64         2u
#define AI_T_I64         3u
#define AI_T_BOOL        4u
#define AI_T_PATH        5u

/* Rejection reasons (§5). Ordered by the layer that refuses. */
enum ai_rej {
    AI_REJ_OK       = 0,
    AI_REJ_SHORT    = 1,   /* framing */
    AI_REJ_MAGIC    = 2,
    AI_REJ_VERSION  = 3,
    AI_REJ_KIND     = 4,
    AI_REJ_LENGTH   = 5,
    AI_REJ_CRC      = 6,
    AI_REJ_OPCODE   = 7,   /* schema */
    AI_REJ_ARGC     = 8,
    AI_REJ_ARGTYPE  = 9,   /* type */
    AI_REJ_ARGLEN   = 10,
    AI_REJ_NONASCII = 11,
    AI_REJ_PATH     = 12,  /* semantic */
    AI_REJ_TRAILING = 13,  /* schema */
    AI_REJ_NOCAPS   = 14   /* policy (advisory; kernel remains authoritative) */
};

typedef struct {
    uint16_t type;
    uint16_t len;                    /* payload bytes as they appeared on the wire */
    char     s[AI_STR_MAX + 1];      /* AI_T_STR / AI_T_PATH: NUL-terminated       */
    uint64_t u;                      /* AI_T_U64 / AI_T_BOOL                        */
    int64_t  i;                      /* AI_T_I64                                    */
} ai_arg_t;

typedef struct {
    uint16_t kind;
    uint32_t seq;
    uint16_t opcode;
    uint16_t n_args;
    ai_arg_t args[AI_ARG_MAX];
} ai_ast_t;

/* CRC-32, IEEE 802.3 reflected (poly 0xEDB88320) — byte-identical to Python's
 * zlib.crc32(), which is what the host bridge uses. */
uint32_t ai_crc32(const uint8_t *p, uint32_t n);

/* HMAC-SHA-256 for authenticated operator approvals. */
void ai_hmac_sha256(const uint8_t *key, uint32_t key_len,
                    const uint8_t *msg, uint32_t msg_len,
                    uint8_t out[32]);

/* 1 if `s` (len bytes, no NUL required) is a legal SUTRA path per §4. Stricter
 * than the kernel's fat_pack_83() on purpose: a strict subset, never a superset. */
int ai_path_valid(const char *s, uint32_t len);

/* Upper-case canonical form of a valid path into out[AI_PATH_MAX+1]. */
void ai_path_canon(const char *s, uint32_t len, char *out);

/* Framing + generic argument decode. Returns AI_REJ_OK and fills *out, or the
 * reason it refused. Never reads outside [buf, buf+n). Opcode/argument-shape and
 * capability checks belong to the registry (ai_tools.h) and run after this. */
int ai_decode(const uint8_t *buf, uint32_t n, ai_ast_t *out);

/* Encode one frame. Returns total bytes written, or 0 if it would not fit `cap`
 * or an argument is malformed. */
uint32_t ai_encode(uint16_t kind, uint32_t seq, uint16_t opcode,
                   const ai_arg_t *args, uint16_t n_args,
                   uint8_t *out, uint32_t cap);

/* Fill `a` as an AI_T_STR / AI_T_PATH argument from a NUL-terminated string,
 * truncating at AI_STR_MAX. Returns the length stored. (Freestanding: there is
 * no strlen here.) */
uint16_t ai_arg_set_str(ai_arg_t *a, uint16_t type, const char *s);

/* Stable short name for logs and error frames ("crc", "path", ...). */
const char *ai_rej_name(int r);

#endif /* SUTRA_AI_AST_H */
