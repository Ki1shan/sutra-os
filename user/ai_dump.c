#include <stdint.h>
#include "qwen_runtime.h"

static inline void write_str(const char *s) {
    int n = 0; while (s[n]) n++;
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(1), "D"(1), "S"(s), "d"(n));
}

static inline void write_char(char c) {
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(1), "D"(1), "S"(&c), "d"(1));
}

static inline void write_int(int32_t v) {
    if (v == 0) { write_char('0'); return; }
    if (v < 0) { write_char('-'); v = -v; }
    char buf[16];
    int i = 14;
    buf[15] = 0;
    while (v > 0) {
        buf[i--] = '0' + (v % 10);
        v /= 10;
    }
    write_str(&buf[i + 1]);
}

static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

int32_t hidden[1024];
int32_t logits[151936];
uint8_t embed_bf16[2048];

static int read_embed_chunk(uint32_t element_offset, const uint8_t *bytes, uint32_t elements, void *context) {
    uint8_t *dest = (uint8_t *)context;
    for (uint32_t i = 0; i < elements * 2; i++) {
        dest[element_offset * 2 + i] = bytes[i];
    }
    return 1;
}

static int save_logit(uint32_t token_id, int32_t logit_q16, void *context) {
    int32_t *arr = (int32_t *)context;
    if (token_id < 151936) arr[token_id] = logit_q16;
    return 1;
}

void _start(void) {
    write_str("[ai_dump] started\n");
    
    if (qwen_runtime_resident_load() != QWEN_RESIDENT_CHUNKED) {
        write_str("[ai_dump] resident load failed\n");
        sys_exit(1);
    }
    write_str("[ai_dump] loaded model\n");

    /* read embedding for token 151644 */
    if (qwen_runtime_stream_bf16("model.embed_tokens.weight", 151644 * 1024, 1024, read_embed_chunk, embed_bf16) != QWEN_STREAM_OK) {
        write_str("[ai_dump] embedding read failed\n");
        sys_exit(1);
    }

    if (qwen_runtime_stream_all_layers(embed_bf16, 1, hidden) != QWEN_STREAM_OK) {
        write_str("[ai_dump] stream layers failed\n");
        sys_exit(1);
    }

    if (qwen_runtime_stream_full_logits(hidden, 151936, save_logit, logits) != QWEN_STREAM_OK) {
        write_str("[ai_dump] stream logits failed\n");
        sys_exit(1);
    }

    write_str("[ai_dump] dumped\n");

    /* Write out the captured values in JSON so host test can verify */
    write_str("{\"hidden_q16\":[");
    for (int i = 0; i < 1024; i++) {
        write_int(hidden[i]);
        if (i < 1023) write_str(",");
    }
    write_str("],\"logits_q16\":[");
    for (int i = 0; i < 151936; i++) {
        write_int(logits[i]);
        if (i < 151935) write_str(",");
    }
    write_str("]}\n");

    sys_exit(0);
    for (;;) { }
}
