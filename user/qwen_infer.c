#include <stdint.h>
#include "qwen_runtime.h"

static inline void print(const char *s) {
    int n = 0; while (s[n]) n++;
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(1), "D"(1), "S"(s), "d"(n));
}
static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

void _start(void) {
    print("[qwen-fixture] bounded Qwen-compatible BF16 one-layer inference\n");
    if (qwen_runtime_fixture_infer()) {
        print("[qwen-fixture] token=1 logits=1,2\n");
        print("[qwen-fixture] INFERENCE PASS\n");
        sys_exit(0);
    }
    print("[qwen-fixture] INFERENCE FAIL\n");
    sys_exit(1);
    for (;;) { }
}
