/* tests/host/test_ai_directive.c — the tool-directive parser + the auto-run gate.
 *
 * Two properties, both unfakeable:
 *
 *  (1) PARSER (user/ai_directive.h, the exact code the service runs): ai_directive_span
 *      finds a complete <tool>...</tool> and nothing else; ai_directive_split cuts the
 *      inner text on '|' and trims each field. A stub that "returns success" cannot
 *      satisfy the offset/trim assertions.
 *
 *  (2) AUTO-RUN GATE over the REAL registry (user/ai_tools.c, linked with the same host
 *      handler stubs test_ai_tools.c uses): the property the whole agentic loop rests on
 *      is "a tool the model names is auto-dispatched ONLY if it is implemented, read-only,
 *      and needs no operator confirmation." We assert that over every shipping tool, and
 *      assert that at least one real mutating tool exists and is correctly refused — so a
 *      future registry edit that made a mutating tool auto-runnable fails HERE.
 *
 *   gcc -O2 -std=c11 -Wall -Wextra -I user \
 *       tests/host/test_ai_directive.c user/ai_tools.c tests/kernel/stub_ai_exec.c \
 *       -o /tmp/tad && /tmp/tad
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../user/ai_directive.h"
#include "../../user/ai_tools.h"

static int fails = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("  FAIL %s\n", msg); fails++; } \
                           else       { printf("  ok   %s\n", msg); } } while (0)

/* mirror of the service's gate (user/ai_service.c tool_auto_runnable) — one line, so
 * duplicating it here is cheaper than exposing it, and the property it encodes is what
 * we are pinning. */
static int auto_runnable(const ai_tool_t *t)
{
    return t && t->implemented && t->risk_class == AI_RISK_READ_ONLY &&
           !t->requires_confirmation;
}

static void test_parser(void)
{
    printf("parser:\n");
    const char *inner; uint32_t il, keep;

    const char *a = "hi <tool>fs.read|/A.TXT</tool> bye";
    CHECK(ai_directive_span(a, (uint32_t)strlen(a), &inner, &il, &keep), "span: finds directive");
    CHECK(il == 14 && strncmp(inner, "fs.read|/A.TXT", 14) == 0, "span: inner is exactly between tags");
    CHECK(keep == (uint32_t)(strstr(a, "</tool>") - a) + 7u, "span: turn_keep includes close tag");

    const char *none = "just a plain answer, no tools here";
    CHECK(!ai_directive_span(none, (uint32_t)strlen(none), &inner, &il, &keep), "span: rejects no-directive");

    const char *bad = "</tool> before <tool>";       /* close precedes open */
    CHECK(!ai_directive_span(bad, (uint32_t)strlen(bad), &inner, &il, &keep), "span: rejects mis-ordered tags");

    const char *fp[1u + AI_ARG_MAX]; uint32_t fl[1u + AI_ARG_MAX], nf;
    const char *c = "  fs.read  |  /DIR/F.TXT  ";
    ai_directive_split(c, (uint32_t)strlen(c), fp, fl, &nf);
    CHECK(nf == 2, "split: two fields");
    CHECK(fl[0] == 7 && strncmp(fp[0], "fs.read", 7) == 0, "split: name trimmed");
    CHECK(fl[1] == 10 && strncmp(fp[1], "/DIR/F.TXT", 10) == 0, "split: arg trimmed");

    const char *one = "sys.observe";                  /* zero-arg tool: single field */
    ai_directive_split(one, (uint32_t)strlen(one), fp, fl, &nf);
    CHECK(nf == 1 && fl[0] == 11, "split: single field, no pipe");

    const char *escaped = "fs.write|/A.TXT|a\\|b\\\\c";
    char decoded[32];
    ai_directive_split(escaped, (uint32_t)strlen(escaped), fp, fl, &nf);
    CHECK(nf == 3, "split: escaped pipe stays inside the text field");
    CHECK(ai_directive_field_copy(fp[2], fl[2], decoded, sizeof decoded) &&
          strcmp(decoded, "a|b\\c") == 0,
          "field copy: escaped pipe and backslash round-trip");
}

static void test_gate(void)
{
    printf("auto-run gate (real registry):\n");
    uint32_t n = 0u; const ai_tool_t *tools = ai_tools(&n);
    CHECK(n > 0u, "registry non-empty");

    int auto_ok = 0, mutating_refused = 0, mutating_seen = 0;
    for (uint32_t i = 0u; i < n; i++) {
        const ai_tool_t *t = &tools[i];
        if (auto_runnable(t)) {
            /* the invariant the loop depends on */
            if (t->implemented && t->risk_class == AI_RISK_READ_ONLY && !t->requires_confirmation)
                auto_ok++;
            else { printf("  FAIL %s auto-runnable but not read-only/impl/no-confirm\n", t->name); fails++; }
        }
        if (t->risk_class != AI_RISK_READ_ONLY) {
            mutating_seen++;
            if (!auto_runnable(t)) mutating_refused++;
            else { printf("  FAIL mutating tool %s is auto-runnable!\n", t->name); fails++; }
        }
    }
    printf("  (%d auto-runnable, %d mutating tools all refused)\n", auto_ok, mutating_refused);
    CHECK(auto_ok > 0, "at least one real read-only tool can auto-run");
    CHECK(mutating_seen > 0, "registry actually contains mutating tools");
    CHECK(mutating_seen == mutating_refused, "EVERY mutating tool is refused from model output");
}

int main(void)
{
    printf("ai tool-directive parser + auto-run gate:\n");
    test_parser();
    test_gate();
    printf(fails ? "\nRESULT: %d FAILED\n" : "\nRESULT: PASSED\n", fails);
    return fails ? 1 : 0;
}
