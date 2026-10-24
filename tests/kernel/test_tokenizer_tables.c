/*
 * test_tokenizer_tables.c — host proof that the generated SUTOK1 table +
 * qwen_runtime_load_tokenizer + qwen_runtime_tokenize_utf8 reproduce the exact
 * HuggingFace token IDs (ai/model/tokenizer_fixtures.json golden output).
 *
 * The pre-tokenizer is not under test here (built separately); each case feeds
 * the HF-computed pieces so this isolates the tables + byte-level BPE + loader.
 * A mismatch means the generated table or the merge engine is wrong.
 *
 * Usage: test_tokenizer_tables <tok.bin>
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../user/qwen_runtime.h"

static uint8_t *slurp(const char *path, uint32_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f); free(buf); return NULL;
    }
    fclose(f);
    *out_len = (uint32_t)n;
    return buf;
}

static int failures = 0;

/* Tokenize one HF piece and confirm it yields exactly `want`. */
static void check_piece(const struct qwen_runtime_tokenizer *tok,
                        const char *piece, const uint32_t *want, uint32_t wlen)
{
    uint32_t ids[64];
    uint32_t count = 0;
    int rc = qwen_runtime_tokenize_utf8((const uint8_t *)piece,
                                        (uint32_t)strlen(piece), tok,
                                        ids, 64, &count);
    if (rc != QWEN_STREAM_OK) {
        printf("  FAIL piece %-12s rc=%d\n", piece, rc);
        failures++;
        return;
    }
    int ok = (count == wlen);
    for (uint32_t i = 0; ok && i < wlen; i++) ok = (ids[i] == want[i]);
    if (!ok) {
        printf("  FAIL piece '%s' got [", piece);
        for (uint32_t i = 0; i < count; i++) printf("%u ", ids[i]);
        printf("] want [");
        for (uint32_t i = 0; i < wlen; i++) printf("%u ", want[i]);
        printf("]\n");
        failures++;
    } else {
        printf("  ok   piece '%s' -> %u token(s)\n", piece, count);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <tok.bin>\n", argv[0]); return 2; }
    uint32_t len = 0;
    uint8_t *blob = slurp(argv[1], &len);
    if (!blob) return 2;

    struct qwen_runtime_tokenizer tok;
    int rc = qwen_runtime_load_tokenizer(blob, len, &tok);
    if (rc != QWEN_STREAM_OK) {
        printf("FAIL load_tokenizer rc=%d\n", rc);
        return 1;
    }
    printf("loaded: vocab=%u merges=%u added=%u flags=0x%x\n",
           tok.vocab_count, tok.merge_count, tok.added_count, tok.flags);

    /* Golden HF pieces for tokenizer_fixtures.json "ascii": "Hello, world!"
     * -> [9707, 11, 1879, 0]. Pieces per the GPT-2/Qwen pre-tokenizer. */
    { uint32_t w[] = {9707}; check_piece(&tok, "Hello", w, 1); }
    { uint32_t w[] = {11};   check_piece(&tok, ",",     w, 1); }
    { uint32_t w[] = {1879}; check_piece(&tok, " world", w, 1); }
    { uint32_t w[] = {0};    check_piece(&tok, "!",     w, 1); }

    /* "whitespace" fixture leading piece: "\t leading" pre-tokenizes to
     * "\t"(197) then " leading"(6388). Feed the two pieces. */
    { uint32_t w[] = {197};  check_piece(&tok, "\t",       w, 1); }
    { uint32_t w[] = {6388}; check_piece(&tok, " leading", w, 1); }

    /* ---- full pre-tokenize + encode: real text -> exact HF token ids ---- */
    {
        uint32_t ids[64]; uint32_t n = 0;
        uint32_t want[] = {9707, 11, 1879, 0};
        int rc = qwen_runtime_encode_text((const uint8_t *)"Hello, world!", 13,
                                          &tok, ids, 64, &n);
        int ok = (rc == QWEN_STREAM_OK && n == 4);
        for (uint32_t i = 0; ok && i < 4; i++) ok = (ids[i] == want[i]);
        if (!ok) {
            printf("  FAIL encode 'Hello, world!' rc=%d got [", rc);
            for (uint32_t i = 0; i < n; i++) printf("%u ", ids[i]);
            printf("] want [9707 11 1879 0]\n");
            failures++;
        } else {
            printf("  ok   encode 'Hello, world!' -> exact HF ids\n");
        }
        /* decode back must reproduce the text byte-for-byte */
        uint8_t txt[64]; uint32_t tn = 0;
        rc = qwen_runtime_decode_tokens(&tok, want, 4, txt, 64, &tn);
        if (rc != QWEN_STREAM_OK || tn != 13 ||
            memcmp(txt, "Hello, world!", 13) != 0) {
            printf("  FAIL decode -> '%.*s' (rc=%d len=%u)\n", (int)tn, txt, rc, tn);
            failures++;
        } else {
            printf("  ok   decode ids -> 'Hello, world!'\n");
        }
    }

    /* Exact chat-template token IDs from Hugging Face tokenizers 0.22.2.
     * Special chat markers must be recognized before the text pre-tokenizer
     * splits punctuation and words inside their spelling. */
    {
        static const char prompt[] =
            "<|im_start|>system\n"
            "Answer accurately and briefly. No OS tools are available.\n"
            "<|im_end|>\n"
            "<|im_start|>user\n"
            "What is two plus two? Answer with the word four."
            "<|im_end|>\n"
            "<|im_start|>assistant\n"
            "<think>\n\n</think>\n\n";
        const uint32_t want[] = {
            151644, 8948, 198, 16141, 29257, 323, 26753, 13, 2308, 10085,
            7375, 525, 2500, 624, 151645, 198, 151644, 872, 198, 3838,
            374, 1378, 5519, 1378, 30, 21806, 448, 279, 3409, 3040, 13,
            151645, 198, 151644, 77091, 198, 151667, 271, 151668, 271
        };
        uint32_t ids[64];
        uint32_t n = 0u;
        int rc = qwen_runtime_encode_text((const uint8_t *)prompt,
            (uint32_t)sizeof(prompt) - 1u, &tok, ids, 64u, &n);
        int ok = rc == QWEN_STREAM_OK && n == sizeof(want) / sizeof(want[0]);
        for (uint32_t i = 0u; ok && i < n; i++) ok = ids[i] == want[i];
        if (!ok) {
            printf("  FAIL chat-template encode rc=%d count=%u want=%u\n",
                   rc, n, (uint32_t)(sizeof(want) / sizeof(want[0])));
            failures++;
        } else {
            printf("  ok   chat-template encode -> exact HF ids (%u tokens)\n", n);
        }
    }

    /* ---- code round-trips losslessly (encode then decode == input) ---- */
    {
        const char *code = "int main(void) { return x + 3; }";
        uint32_t clen = (uint32_t)strlen(code);
        uint32_t ids[128]; uint32_t n = 0;
        int rc = qwen_runtime_encode_text((const uint8_t *)code, clen,
                                          &tok, ids, 128, &n);
        uint8_t back[128]; uint32_t bn = 0;
        if (rc == QWEN_STREAM_OK)
            rc = qwen_runtime_decode_tokens(&tok, ids, n, back, 128, &bn);
        if (rc != QWEN_STREAM_OK || bn != clen || memcmp(back, code, clen) != 0) {
            printf("  FAIL code round-trip rc=%d back='%.*s'\n", rc, (int)bn, back);
            failures++;
        } else {
            printf("  ok   code round-trip (%u tokens) -> byte-exact\n", n);
        }
    }

    /* ---- non-ASCII is refused honestly, never mis-split ---- */
    {
        uint32_t ids[64]; uint32_t n = 0;
        int rc = qwen_runtime_encode_text((const uint8_t *)"caf\xc3\xa9", 5,
                                          &tok, ids, 64, &n);
        if (rc != QWEN_STREAM_UNSUPPORTED) {
            printf("  FAIL non-ASCII should be UNSUPPORTED, got rc=%d\n", rc);
            failures++;
        } else {
            printf("  ok   non-ASCII 'caf\\xc3\\xa9' honestly refused (rc=-10)\n");
        }
    }

    free(blob);
    if (failures) { printf("FAIL: %d mismatch(es)\n", failures); return 1; }
    printf("PASS test_tokenizer_tables: SUTOK1 table + loader + BPE reproduce HF IDs\n");
    return 0;
}
