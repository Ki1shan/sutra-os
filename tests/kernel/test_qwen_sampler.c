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

static int32_t reference_bf16_to_q16(uint16_t bits)
{
    uint32_t exponent = (bits >> 7) & 0xffu;
    uint32_t fraction = bits & 0x7fu;
    int negative = (bits & 0x8000u) != 0u;
    int64_t magnitude;
    int shift;

    if (exponent == 0xffu) {
        if (fraction != 0u) return 0;
        return negative ? INT32_MIN : INT32_MAX;
    }
    if (exponent == 0u) {
        magnitude = fraction;
        shift = -117;
    } else {
        magnitude = 128u + fraction;
        shift = (int)exponent - 118;
    }
    if (shift >= 0) {
        if (shift >= 63 || magnitude > ((int64_t)INT32_MAX + 1) /
                ((int64_t)1 << shift))
            return negative ? INT32_MIN : INT32_MAX;
        magnitude <<= shift;
    } else {
        int right = -shift;
        magnitude = right >= 63 ? 0 : magnitude >> right;
    }
    if (negative) magnitude = -magnitude;
    if (magnitude > INT32_MAX) return INT32_MAX;
    if (magnitude < INT32_MIN) return INT32_MIN;
    return (int32_t)magnitude;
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

    int conversion_matches = 1;
    for (uint32_t bits = 0u; bits <= UINT16_MAX; bits++) {
        int32_t actual = qwen_runtime_bf16_to_q16((uint16_t)bits);
        if (actual != reference_bf16_to_q16((uint16_t)bits)) {
            conversion_matches = 0;
            break;
        }
    }
    check(conversion_matches,
          "optimized BF16-to-Q16 conversion matches all 65536 inputs");

    const struct {
        int32_t input;
        int32_t expected;
    } silu_cases[] = {
        {-8 * 65536, -176},
        {-4 * 65536, -4715},
        {-2 * 65536, -15624},
        {-1 * 65536, -17625},
        {0, 0},
        {1 * 65536, 47911},
        {2 * 65536, 115448},
        {4 * 65536, 257429},
        {8 * 65536, 524112},
    };
    valid = 1;
    for (uint32_t i = 0u; i < sizeof(silu_cases) / sizeof(silu_cases[0]); i++) {
        int32_t actual = qwen_runtime_silu_q16(silu_cases[i].input);
        int64_t error = (int64_t)actual - silu_cases[i].expected;
        if (error < -16 || error > 16) valid = 0;
    }
    check(valid, "Q16 SiLU matches the exponential activation within 16 units");

    const struct {
        int32_t angle;
        int32_t sine;
        int32_t cosine;
    } rope_cases[] = {
        {0, 0, 65536},
        {65536, 55147, 35409},
        {131072, 59592, -27273},
        {163840, 39221, -52504},
        {102944, 65536, 0},
        {205887, 0, -65536},
        {-131072, -59592, -27273},
        {542847, 59592, -27273},
        {-542847, -59592, -27273},
    };
    valid = 1;
    for (uint32_t i = 0u; i < sizeof(rope_cases) / sizeof(rope_cases[0]); i++) {
        int32_t sine = 0;
        int32_t cosine = 0;
        rc = qwen_runtime_sincos_q16(rope_cases[i].angle, &sine, &cosine);
        int64_t sine_error = (int64_t)sine - rope_cases[i].sine;
        int64_t cosine_error = (int64_t)cosine - rope_cases[i].cosine;
        if (rc != QWEN_STREAM_OK || sine_error < -2 || sine_error > 2 ||
            cosine_error < -2 || cosine_error > 2) {
            valid = 0;
        }
    }
    check(valid, "Q16 RoPE sine/cosine stay accurate across quadrants");
    check(qwen_runtime_sincos_q16(0, 0, 0) == QWEN_STREAM_BAD_ARGUMENT,
          "Q16 RoPE rejects missing output buffers");

    printf("%u checks, %u failed\n", checks, failures);
    return failures == 0u ? 0 : 1;
}
