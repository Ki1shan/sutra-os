/*
 * user/ai_ast.c — SUTRA canonical AST v1: decode, validate, encode.
 *
 * Pure. No syscalls, no libc, no allocation, no state. Every length is bounds-
 * checked before it is used, and nothing outside [buf, buf+n) is ever read.
 * Spec: ai/schema/sutra_ast_v1.md. Host proof: tests/kernel/test_ai_ast.c.
 */

#include "ai_ast.h"

static const char AI_MAGIC[4] = { 'S', 'U', 'T', 'A' };

/* ---- little-endian accessors (unaligned-safe by construction) ------------- */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
    }
}

static void wr64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
    }
}

/* ---- CRC-32 (IEEE 802.3, reflected). Matches Python zlib.crc32(). --------- */

uint32_t ai_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= (uint32_t)p[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
        }
    }
    return c ^ 0xFFFFFFFFu;
    /* ponytail: bitwise, no 1 KiB table. 4 KiB max per frame at UART speed is
     * nowhere near a bottleneck; add a table only if profiling says so. */
}

/* ---- path semantics (spec §4) --------------------------------------------- */

/* FAT16 8.3 name charset, deliberately narrower than fat_pack_83() accepts.
 * Excludes '/', '.', space, control bytes and every shell/wildcard metacharacter,
 * so traversal and glob tricks are unrepresentable rather than filtered out. */
static int name_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~';
}

int ai_path_valid(const char *s, uint32_t len)
{
    if (!s || len < 2u || len > AI_PATH_MAX) {
        return 0;
    }
    if (s[0] != '/') {
        return 0;               /* must be absolute */
    }
    uint32_t i = 1u, base = 0u, ext = 0u;
    while (i < len && s[i] != '.') {
        if (!name_char(s[i]) || ++base > 8u) {
            return 0;
        }
        i++;
    }
    if (base == 0u) {
        return 0;               /* "/" or "/.EXT" */
    }
    if (i < len) {              /* s[i] == '.' */
        i++;
        while (i < len) {
            if (!name_char(s[i]) || ++ext > 3u) {
                return 0;       /* a second '.' or a '/' fails name_char here */
            }
            i++;
        }
        if (ext == 0u) {
            return 0;           /* trailing dot */
        }
    }
    return 1;
}

void ai_path_canon(const char *s, uint32_t len, char *out)
{
    uint32_t i = 0;
    if (!s || !out) {
        return;
    }
    for (; i < len && i < AI_PATH_MAX; i++) {
        char c = s[i];
        out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    out[i] = '\0';
}

/* ---- helpers --------------------------------------------------------------- */

static int kind_ok(uint16_t k)
{
    return k >= AI_KIND_HELLO && k <= AI_KIND_CANCEL;
}

/* Wire payload size for an argument, or -1 if its type is unknown. */
static int32_t arg_payload_len(const ai_arg_t *a)
{
    switch (a->type) {
    case AI_T_STR:
    case AI_T_PATH: return (int32_t)a->len;
    case AI_T_U64:
    case AI_T_I64:  return 8;
    case AI_T_BOOL: return 1;
    default:        return -1;
    }
}

uint16_t ai_arg_set_str(ai_arg_t *a, uint16_t type, const char *s)
{
    uint16_t n = 0;
    if (!a || !s) {
        return 0;
    }
    while (s[n] && n < AI_STR_MAX) {
        a->s[n] = s[n];
        n++;
    }
    a->s[n] = '\0';
    a->type = type;
    a->len  = n;
    a->u    = 0;
    a->i    = 0;
    return n;
}

/* ---- decode: framing, then generic argument shape ------------------------- */

int ai_decode(const uint8_t *buf, uint32_t n, ai_ast_t *out)
{
    if (!buf || !out || n < AI_HDR_SIZE) {
        return AI_REJ_SHORT;
    }
    for (int i = 0; i < 4; i++) {
        if ((char)buf[i] != AI_MAGIC[i]) {
            return AI_REJ_MAGIC;
        }
    }
    if (rd16(buf + 4) != AI_SCHEMA_VER) {
        return AI_REJ_VERSION;      /* never best-effort parse a future version */
    }
    uint16_t kind = rd16(buf + 6);
    if (!kind_ok(kind)) {
        return AI_REJ_KIND;
    }
    uint32_t blen = rd32(buf + 12);
    if (blen > AI_BODY_MAX || blen < 4u || n - AI_HDR_SIZE < blen) {
        return AI_REJ_LENGTH;       /* every kind carries opcode + n_args */
    }
    const uint8_t *b = buf + AI_HDR_SIZE;
    if (ai_crc32(b, blen) != rd32(buf + 16)) {
        return AI_REJ_CRC;
    }

    uint16_t nargs = rd16(b + 2);
    if (nargs > AI_ARG_MAX) {
        return AI_REJ_ARGC;
    }
    out->kind   = kind;
    out->seq    = rd32(buf + 8);
    out->opcode = rd16(b);
    out->n_args = nargs;

    uint32_t off = 4u;
    for (uint16_t a = 0; a < nargs; a++) {
        if (blen - off < 4u) {
            return AI_REJ_ARGLEN;
        }
        uint16_t t = rd16(b + off);
        uint32_t l = (uint32_t)rd16(b + off + 2);
        off += 4u;
        if (l > AI_STR_MAX || blen - off < l) {
            return AI_REJ_ARGLEN;
        }
        ai_arg_t *ap = &out->args[a];
        ap->type = t;
        ap->len  = (uint16_t)l;
        ap->u    = 0;
        ap->i    = 0;
        ap->s[0] = '\0';

        switch (t) {
        case AI_T_STR:
        case AI_T_PATH:
            if (l == 0u) {
                return AI_REJ_ARGLEN;   /* an empty name is never meaningful */
            }
            for (uint32_t k = 0; k < l; k++) {
                uint8_t c = b[off + k];
                if (c < 0x20u || c > 0x7Eu) {
                    return AI_REJ_NONASCII;
                }
                ap->s[k] = (char)c;
            }
            ap->s[l] = '\0';
            if (t == AI_T_PATH) {
                if (!ai_path_valid(ap->s, l)) {
                    return AI_REJ_PATH;
                }
                ai_path_canon(ap->s, l, ap->s);  /* in place: forward, index-wise */
            }
            break;
        case AI_T_U64:
            if (l != 8u) { return AI_REJ_ARGLEN; }
            ap->u = rd64(b + off);
            break;
        case AI_T_I64:
            if (l != 8u) { return AI_REJ_ARGLEN; }
            ap->i = (int64_t)rd64(b + off);
            break;
        case AI_T_BOOL:
            if (l != 1u) { return AI_REJ_ARGLEN; }
            if (b[off] > 1u) { return AI_REJ_ARGTYPE; }  /* bool is 0 or 1 only */
            ap->u = (uint64_t)b[off];
            break;
        default:
            return AI_REJ_ARGTYPE;
        }
        off += l;
    }
    if (off != blen) {
        return AI_REJ_TRAILING;     /* every byte must be accounted for */
    }
    return AI_REJ_OK;
}

/* ---- encode ---------------------------------------------------------------- */

uint32_t ai_encode(uint16_t kind, uint32_t seq, uint16_t opcode,
                   const ai_arg_t *args, uint16_t n_args,
                   uint8_t *out, uint32_t cap)
{
    if (!out || !kind_ok(kind) || n_args > AI_ARG_MAX) {
        return 0;
    }
    if (n_args > 0 && !args) {
        return 0;
    }

    /* Size the body, refusing anything we would not accept on decode. */
    uint32_t blen = 4u;
    for (uint16_t a = 0; a < n_args; a++) {
        int32_t pl = arg_payload_len(&args[a]);
        if (pl < 0) {
            return 0;
        }
        if (args[a].type == AI_T_STR || args[a].type == AI_T_PATH) {
            if (pl == 0 || (uint32_t)pl > AI_STR_MAX) {
                return 0;
            }
            for (int32_t k = 0; k < pl; k++) {
                uint8_t c = (uint8_t)args[a].s[k];
                if (c < 0x20u || c > 0x7Eu) {
                    return 0;
                }
            }
            if (args[a].type == AI_T_PATH &&
                !ai_path_valid(args[a].s, (uint32_t)pl)) {
                return 0;
            }
        }
        if (args[a].type == AI_T_BOOL && args[a].u > 1u) {
            return 0;
        }
        blen += 4u + (uint32_t)pl;
    }
    if (blen > AI_BODY_MAX || cap < AI_HDR_SIZE + blen) {
        return 0;
    }

    for (int i = 0; i < 4; i++) {
        out[i] = (uint8_t)AI_MAGIC[i];
    }
    wr16(out + 4, (uint16_t)AI_SCHEMA_VER);
    wr16(out + 6, kind);
    wr32(out + 8, seq);
    wr32(out + 12, blen);

    uint8_t *b = out + AI_HDR_SIZE;
    wr16(b, opcode);
    wr16(b + 2, n_args);
    uint32_t off = 4u;
    for (uint16_t a = 0; a < n_args; a++) {
        uint32_t pl = (uint32_t)arg_payload_len(&args[a]);
        wr16(b + off, args[a].type);
        wr16(b + off + 2, (uint16_t)pl);
        off += 4u;
        switch (args[a].type) {
        case AI_T_STR:
        case AI_T_PATH:
            for (uint32_t k = 0; k < pl; k++) {
                b[off + k] = (uint8_t)args[a].s[k];
            }
            break;
        case AI_T_U64:  wr64(b + off, args[a].u); break;
        case AI_T_I64:  wr64(b + off, (uint64_t)args[a].i); break;
        default:        b[off] = (uint8_t)args[a].u; break;   /* AI_T_BOOL */
        }
        off += pl;
    }
    wr32(out + 16, ai_crc32(b, blen));
    return AI_HDR_SIZE + blen;
}

const char *ai_rej_name(int r)
{
    switch (r) {
    case AI_REJ_OK:       return "ok";
    case AI_REJ_SHORT:    return "short";
    case AI_REJ_MAGIC:    return "magic";
    case AI_REJ_VERSION:  return "version";
    case AI_REJ_KIND:     return "kind";
    case AI_REJ_LENGTH:   return "length";
    case AI_REJ_CRC:      return "crc";
    case AI_REJ_OPCODE:   return "opcode";
    case AI_REJ_ARGC:     return "argc";
    case AI_REJ_ARGTYPE:  return "argtype";
    case AI_REJ_ARGLEN:   return "arglen";
    case AI_REJ_NONASCII: return "nonascii";
    case AI_REJ_PATH:     return "path";
    case AI_REJ_TRAILING: return "trailing";
    case AI_REJ_NOCAPS:   return "nocaps";
    default:              return "unknown";
    }
}

