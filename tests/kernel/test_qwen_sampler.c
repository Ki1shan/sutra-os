#include <stdint.h>
#include <stdio.h>

#include "../../user/qwen_runtime.h"

static uint32_t checks;
static uint32_t failures;

static void check(int passed, const char *name)
{
    checks++;
    if (passed) {
        printf("PASS: %s\n", name);
    } else {
        printf("FAIL: %s\n", name);
        failures++;
    }
}

int main(void)
{
    const int32_t logits[] = {65536, 0};
    uint32_t state = 0u;
    uint32_t token_id = UINT32_MAX;

    int rc = qwen_runtime_sample_logits(logits, 2u, 1u, 65536,
                                        &state, &token_id);
    check(rc == QWEN_STREAM_OK && token_id == 0u,
          "top-k one always selects the highest logit");

    const int32_t three_logit_gap[] = {3 * 65536, 0};
    state = 0u;
    uint32_t lower_candidate_count = 0u;
    int valid = 1;
    for (uint32_t sample = 0u; sample < 10000u; sample++) {
        rc = qwen_runtime_sample_logits(three_logit_gap, 2u, 2u, 65536,
                                        &state, &token_id);
        if (rc != QWEN_STREAM_OK) valid = 0;
        if (token_id == 1u) lower_candidate_count++;
    }
    check(valid && lower_candidate_count >= 400u &&
          lower_candidate_count <= 700u,
          "integer softmax suppresses candidates by their logit gap");

    rc = qwen_runtime_sample_logits(logits, 2u, 2u, 0,
                                    &state, &token_id);
    check(rc == QWEN_STREAM_BAD_ARGUMENT,
          "zero temperature is rejected");

    printf("%u checks, %u failed\n", checks, failures);
    return failures == 0u ? 0 : 1;
}
