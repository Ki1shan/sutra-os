/* user/ai_directive.h — pure parsing of a model-emitted tool directive.
 *
 * The agentic loop lets the model ask for a tool by writing, in its turn,
 *     <tool>NAME|ARG1|ARG2</tool>
 * Everything security-relevant about that call (opcode/argc/argtype/caps/CRC/path
 * canon) is enforced downstream by ai_encode/ai_decode/ai_validate_action — this
 * header only turns the raw bytes into (name, fields). It is deliberately pure (no
 * syscalls, no globals) so tests/host/test_ai_directive.c exercises the SAME code
 * that ships, and so a parser bug (a bad tag offset, a mis-trimmed field) fails a
 * host assert rather than silently mis-routing a call. NEVER fabricates a call:
 * "no directive present" is a distinct, honest result the caller answers plainly.
 */
#ifndef SUTRA_AI_DIRECTIVE_H
#define SUTRA_AI_DIRECTIVE_H
#include <stdint.h>
#include "ai_ast.h"   /* AI_ARG_MAX */

#define AI_TOOL_OPEN   "<tool>"
#define AI_TOOL_CLOSE  "</tool>"

static uint32_t ai_dir_strlen(const char *s) { uint32_t n = 0u; while (s[n]) n++; return n; }

/* First index of NUL-terminated needle in hay[0..hlen), or -1. */
static int ai_dir_find(const char *hay, uint32_t hlen, const char *needle)
{
    uint32_t nl = ai_dir_strlen(needle);
    if (nl == 0u || nl > hlen) return -1;
    for (uint32_t i = 0u; i + nl <= hlen; i++) {
        uint32_t j = 0u;
        while (j < nl && hay[i + j] == needle[j]) j++;
        if (j == nl) return (int)i;
    }
    return -1;
}

/* Locate a complete <tool>...</tool> in text[0..len). On success returns 1 and sets
 * inner and inner_len to the bytes strictly between the tags, and *turn_keep to the
 * byte count up to and including </tool> (what the caller records as the assistant
 * turn). Returns 0 if no complete, well-ordered directive is present. */
static int ai_directive_span(const char *text, uint32_t len,
                             const char **inner, uint32_t *inner_len,
                             uint32_t *turn_keep)
{
    int op = ai_dir_find(text, len, AI_TOOL_OPEN);
    int cl = ai_dir_find(text, len, AI_TOOL_CLOSE);
    uint32_t ol = ai_dir_strlen(AI_TOOL_OPEN);   /* 6 */
    uint32_t clen = ai_dir_strlen(AI_TOOL_CLOSE); /* 7 */
    if (op < 0 || cl < 0 || cl < op + (int)ol) return 0;  /* need open, then close */
    *inner = text + op + ol;
    *inner_len = (uint32_t)cl - ((uint32_t)op + ol);
    *turn_keep = (uint32_t)cl + clen;
    return 1;
}

/* Split content[0..clen) on '|' into up to 1+AI_ARG_MAX fields, trimming ASCII
 * whitespace from each. Fills fp[i]/fl[i] (pointers into content) and *nf. fp[0] is
 * the tool name. Excess '|' beyond the field cap are folded into the last field's
 * scan bound implicitly (we simply stop taking fields), which downstream argc check
 * then rejects — no field is ever fabricated. */
static void ai_directive_split(const char *content, uint32_t clen,
                               const char **fp, uint32_t *fl, uint32_t *nf)
{
    uint32_t n = 0u, i = 0u;
    while (n < 1u + (uint32_t)AI_ARG_MAX) {
        uint32_t s = i;
        while (i < clen && content[i] != '|') i++;
        uint32_t a = s, b = i;
        while (a < b && (content[a]==' '||content[a]=='\n'||content[a]=='\r'||content[a]=='\t')) a++;
        while (b > a && (content[b-1]==' '||content[b-1]=='\n'||content[b-1]=='\r'||content[b-1]=='\t')) b--;
        fp[n] = content + a; fl[n] = b - a; n++;
        if (i >= clen) break;
        i++;  /* skip '|' */
    }
    *nf = n;
}

#endif /* SUTRA_AI_DIRECTIVE_H */
