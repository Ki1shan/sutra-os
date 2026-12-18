/*
 * Bounded native Qwen3 package loader milestone.
 *
 * The production package path uses bounded streaming reads and fixed-point
 * arithmetic.  Its full-layer entry point can execute all 28 decoder layers
 * for at most 16 positions; the probe below remains a cheap metadata/layer-0
 * diagnostic and does not claim to be an inference benchmark.
 */
#include <stdint.h>
#include "qwen_runtime.h"

#define SC_WRITE       1u
#define SC_FILE_OPEN  12u
#define SC_FILE_READ  13u
#define SC_FILE_CLOSE 15u
#define SYS_FILE_SEEK 21u
#define O_RDONLY       1u
#define SC_UPTIME_MS  23u

#define HEADER_MAX   65536u
#define CONFIG_MAX    4096u
#define TENSOR_BYTES    64u
#define MAX_SKIP      65536u
#define INDEX_MAX     65536u
#define INDEX_MAGIC   "SUTIDX1\0"
#define INDEX_MAGIC_LEN 8u
#define INDEX_RECORD_BYTES 36u
#define INDEX_DTYPE_BF16 1u
#define INDEX_MAX_RANK 4u

static uint8_t g_header[HEADER_MAX];
static uint8_t g_config[CONFIG_MAX];
static uint8_t g_io[512];
static uint8_t g_index[INDEX_MAX];
static uint32_t g_index_length;
static int g_index_state;
static char g_index_cached_name[96];
static uint32_t g_index_cached_name_length;
static uint64_t g_index_cached_offset;
static uint64_t g_index_cached_size;
static int g_index_cache_valid;
/* Token-0's bounded real embedding row; never used as an inference claim. */
static uint8_t g_projection_hidden[QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u];
/* Static storage keeps the production arithmetic path off the guest stack. */
static uint8_t g_real_weight[QWEN_RUNTIME_MAX_ELEMENTS * 2u];
static int32_t g_real_norm[QWEN_RUNTIME_MAX_ELEMENTS];
static int32_t g_rms_values[QWEN_RUNTIME_MAX_ELEMENTS];
/* The FFN gate owns only vectors: no 3072x1024 matrix is materialized. */
static int32_t g_ffn_gate[QWEN_RUNTIME_FFN_ELEMENTS];
static int32_t g_ffn_up[QWEN_RUNTIME_FFN_ELEMENTS];
static int32_t g_ffn_activation[QWEN_RUNTIME_FFN_ELEMENTS];
static int32_t g_ffn_hidden[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_transformer_q[QWEN_RUNTIME_Q_ELEMENTS];
static int32_t g_transformer_k[QWEN_RUNTIME_KV_ELEMENTS];
static int32_t g_transformer_v[QWEN_RUNTIME_KV_ELEMENTS];
static int32_t g_transformer_q_norm[QWEN_RUNTIME_Q_ELEMENTS];
static int32_t g_transformer_k_norm[QWEN_RUNTIME_KV_ELEMENTS];
static int32_t g_transformer_output[QWEN_RUNTIME_Q_ELEMENTS];
static int32_t g_final_norm[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_final_norm_weight[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_q_norm_weight[QWEN_RUNTIME_HEAD_DIM];
static int32_t g_k_norm_weight[QWEN_RUNTIME_HEAD_DIM];
static int32_t g_kv_cache[QWEN_RUNTIME_LAYER_COUNT]
                          [QWEN_RUNTIME_KV_CACHE_TOKENS]
                          [QWEN_RUNTIME_KV_ELEMENTS];
static int32_t g_k_cache[QWEN_RUNTIME_LAYER_COUNT]
                        [QWEN_RUNTIME_KV_CACHE_TOKENS]
                        [QWEN_RUNTIME_KV_ELEMENTS];
/* Persistent count of positions held in the per-layer cache. Prefill sets it
 * to token_count; each decode step appends one and increments it. */
static uint32_t g_cache_len;
static uint32_t g_input_token_ids[QWEN_RUNTIME_MAX_TOKEN_IDS];
static uint32_t g_input_token_count;
static uint16_t g_bpe_symbols[QWEN_RUNTIME_MAX_BPE_SYMBOLS];
static uint16_t g_bpe_start[QWEN_RUNTIME_MAX_BPE_SYMBOLS];
static uint16_t g_bpe_length[QWEN_RUNTIME_MAX_BPE_SYMBOLS];
static uint16_t g_bpe_added[QWEN_RUNTIME_MAX_BPE_SYMBOLS];
static int32_t g_layer_attn[QWEN_RUNTIME_Q_ELEMENTS];
static int32_t g_layer_q[QWEN_RUNTIME_Q_ELEMENTS];
static int32_t g_layer_k[QWEN_RUNTIME_KV_ELEMENTS];
static int32_t g_layer_v[QWEN_RUNTIME_KV_ELEMENTS];
static int32_t g_sequence_hidden[QWEN_RUNTIME_MAX_CONTEXT_TOKENS]
                              [QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_sequence_norm[QWEN_RUNTIME_HIDDEN_ELEMENTS];

/* Optional prefill cache.  A long prompt visits every position through one
 * layer before moving to the next layer, so converting that layer's BF16
 * weights once avoids repeating the same table lookup for every prompt token.
 * The cache is enabled only for full-resident multi-token prefill; decode and
 * chunked mode retain the existing bounded streaming path. */
static int32_t g_cached_input_norm[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_cached_q_norm[QWEN_RUNTIME_HEAD_DIM];
static int32_t g_cached_k_norm[QWEN_RUNTIME_HEAD_DIM];
static int32_t g_cached_post_norm[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_cached_q_weight[
    QWEN_RUNTIME_Q_ELEMENTS * QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_cached_k_weight[
    QWEN_RUNTIME_KV_ELEMENTS * QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_cached_v_weight[
    QWEN_RUNTIME_KV_ELEMENTS * QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_cached_o_weight[
    QWEN_RUNTIME_HIDDEN_ELEMENTS * QWEN_RUNTIME_Q_ELEMENTS];
static int32_t g_cached_gate_weight[
    QWEN_RUNTIME_FFN_ELEMENTS * QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_cached_up_weight[
    QWEN_RUNTIME_FFN_ELEMENTS * QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_cached_down_weight[
    QWEN_RUNTIME_HIDDEN_ELEMENTS * QWEN_RUNTIME_FFN_ELEMENTS];
static uint32_t g_cached_layer = UINT32_MAX;
static int g_layer_cache_enabled;
static void print(const char *s);
static void print_u64(uint64_t v);

#if defined(QWEN_GUEST_PROFILE)
struct qwen_profile_totals {
    uint64_t qkv_ms;
    uint64_t attention_ms;
    uint64_t attention_output_ms;
    uint64_t mlp_ms;
};

static struct qwen_profile_totals g_profile_totals;

static uint64_t profile_now_ms(void)
{
    uint64_t now;
    __asm__ volatile("int $0x80" : "=a"(now)
                     : "a"(SC_UPTIME_MS) : "memory");
    return now;
}

static void profile_report(const char *operation)
{
    print("[qwen] profile operation=");
    print(operation);
    print(" qkv_ms=");
    print_u64(g_profile_totals.qkv_ms);
    print(" attention_ms=");
    print_u64(g_profile_totals.attention_ms);
    print(" attention_output_ms=");
    print_u64(g_profile_totals.attention_output_ms);
    print(" mlp_ms=");
    print_u64(g_profile_totals.mlp_ms);
    print("\n");
}
#endif

/* Q32.32 inverse frequencies: theta^(-2*i/128), as in Qwen3's RoPE.
 * Keeping the table in Q32 preserves low frequencies at long positions. */
static const uint64_t g_rope_frequency_q32[QWEN_RUNTIME_HEAD_DIM / 2u] = {
    4294967296ull, 3461065842ull, 2789072870ull, 2247552584ull,
    1811172691ull, 1459519364ull, 1176142277ull, 947785066ull,
    763765191ull, 615474212ull, 495975086ull, 399677648ull,
    322077110ull, 259543323ull, 209150959ull, 168542667ull,
    135818791ull, 109448512ull, 88198228ull, 71073853ull,
    57274309ull, 46154055ull, 37192884ull, 29971595ull,
    24152376ull, 19463004ull, 15684109ull, 12638917ull,
    10184973ull, 8207481ull, 6613934ull, 5329787ull,
    4294967ull, 3461066ull, 2789073ull, 2247553ull,
    1811173ull, 1459519ull, 1176142ull, 947785ull,
    763765ull, 615474ull, 495975ull, 399678ull,
    322077ull, 259543ull, 209151ull, 168543ull,
    135819ull, 109449ull, 88198ull, 71074ull,
    57274ull, 46154ull, 37193ull, 29972ull,
    24152ull, 19463ull, 15684ull, 12639ull,
    10185ull, 8207ull, 6614ull, 5330ull
};

static int projection_hidden_chunk(uint32_t element_offset, const uint8_t *bytes,
                                   uint32_t elements, void *context);
static int stream_q16_projection(const char *name, uint32_t row,
                                 uint32_t columns, const int32_t *vector,
                                 int32_t *out);

static int64_t sc_write(const char *s, uint32_t n)
{
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r)
                     : "a"(SC_WRITE), "D"(1), "S"(s), "d"(n)
                     : "memory");
    return r;
}

static void print(const char *s)
{
    uint32_t n = 0;
    while (s[n]) { n++; }
    (void)sc_write(s, n);
}

static void print_u64(uint64_t v)
{
    char b[24];
    int i = 23;
    b[i--] = '\0';
    if (v == 0) { b[i--] = '0'; }
    while (v != 0) {
        b[i--] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    print(&b[i + 1]);
}

static void print_i64(int64_t v)
{
    if (v < 0) {
        print("-");
        print_u64((uint64_t)(-v));
    } else {
        print_u64((uint64_t)v);
    }
}

static void runtime_stage(const char *stage, int result)
{
    print("[qwen] ");
    print(stage);
    print(" result=");
    print_i64((int64_t)result);
    print("\n");
}

static int read_exact(int fd, uint8_t *dst, uint32_t len)
{
    uint32_t done = 0;
    while (done < len) {
        uint32_t want = len - done;
        if (want > 4096u) { want = 4096u; }
        int64_t n;
        __asm__ volatile("int $0x80" : "=a"(n)
                         : "a"(SC_FILE_READ), "D"((uint64_t)fd),
                           "S"(dst + done), "d"(want)
                         : "memory");
        if (n <= 0 || (uint64_t)n > want) {         return -1; }
        done += (uint32_t)n;
    }
    return 1;
}

static int discard_exact(int fd, uint64_t len)
{
    while (len != 0) {
        uint32_t want = len > sizeof(g_io) ? (uint32_t)sizeof(g_io) : (uint32_t)len;
        int64_t n;
        __asm__ volatile("int $0x80" : "=a"(n)
                         : "a"(SC_FILE_READ), "D"((uint64_t)fd),
                           "S"(g_io), "d"(want)
                         : "memory");
        if (n <= 0 || (uint64_t)n > want) { return 0; }
        len -= (uint32_t)n;
    }
    return 1;
}

static int open_ro(const char *path)
{
    int64_t fd;
    __asm__ volatile("int $0x80" : "=a"(fd)
                     : "a"(SC_FILE_OPEN), "D"(path), "S"(O_RDONLY)
                     : "memory");
    return (int)fd;
}

static void close_fd(int fd)
{
    int64_t ignored;
    __asm__ volatile("int $0x80" : "=a"(ignored)
                     : "a"(SC_FILE_CLOSE), "D"((uint64_t)fd)
                     : "memory");
}

static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; i++) { v |= (uint64_t)p[i] << (i * 8u); }
    return v;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static int bytes_equal(const uint8_t *left, const char *right, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (left[i] != (uint8_t)right[i]) { return 0; }
    }
    return 1;
}

static int seek_fd(int fd, uint64_t offset)
{
    if (offset > UINT32_MAX) { return 0; }
    int64_t result;
    __asm__ volatile("int $0x80" : "=a"(result)
                     : "a"(SYS_FILE_SEEK), "D"((uint64_t)fd), "S"(offset)
                     : "memory");
    return result == 0;
}

static uint32_t read_index(void)
{
    if (g_index_state > 0) return g_index_length;
    if (g_index_state < 0) return 0;
    int fd = open_ro("/MODEL.IDX");
    if (fd < 0) {
        g_index_state = -1;
        return 0;
    }
    uint32_t total = 0;
    while (total < INDEX_MAX) {
        uint32_t want = INDEX_MAX - total;
        if (want > sizeof(g_io)) { want = sizeof(g_io); }
        int64_t got;
        __asm__ volatile("int $0x80" : "=a"(got)
                         : "a"(SC_FILE_READ), "D"((uint64_t)fd),
                           "S"(g_index + total), "d"((uint64_t)want)
                         : "memory");
        if (got <= 0 || (uint64_t)got > want) {
            close_fd(fd);
            g_index_state = -1;
            return 0;
        }
        total += (uint32_t)got;
        if ((uint32_t)got < want) { break; }
    }
    if (total == INDEX_MAX) {
        int64_t extra;
        __asm__ volatile("int $0x80" : "=a"(extra)
                         : "a"(SC_FILE_READ), "D"((uint64_t)fd),
                           "S"(g_io), "d"(1u) : "memory");
        if (extra > 0) {
            close_fd(fd);
            g_index_state = -1;
            return 0;
        }
    }
    close_fd(fd);
    g_index_length = total;
    g_index_state = 1;
    return total;
}

static int index_find(const char *wanted, uint64_t *offset, uint64_t *size)
{
    uint32_t n;
    uint32_t wanted_len = 0;
    if (!wanted || !offset || !size) { return -1; }
    while (wanted[wanted_len]) { wanted_len++; }
    n = read_index();
    if (n < 16u || !bytes_equal(g_index, INDEX_MAGIC, INDEX_MAGIC_LEN) ||
        le32(g_index + 8u) != 1u) { return -1; }
    if (g_index_cache_valid &&
        wanted_len == g_index_cached_name_length &&
        bytes_equal((const uint8_t *)g_index_cached_name, wanted, wanted_len)) {
        *offset = g_index_cached_offset;
        *size = g_index_cached_size;
        return 1;
    }
    uint32_t count = le32(g_index + 12u);
    uint32_t at = 16u;
    for (uint32_t record = 0; record < count; record++) {
        if (at > n || n - at < INDEX_RECORD_BYTES) { return -1; }
        uint16_t name_len = le16(g_index + at);
        uint8_t rank = g_index[at + 2u];
        uint8_t dtype = g_index[at + 3u];
        uint64_t data_offset = le64(g_index + at + 4u);
        uint64_t data_size = le64(g_index + at + 12u);
        at += INDEX_RECORD_BYTES;
        if (name_len == 0u || rank > INDEX_MAX_RANK ||
            data_size > UINT64_MAX - data_offset ||
            dtype != INDEX_DTYPE_BF16 || at > n || name_len > n - at) {
            return -1;
        }
        if (name_len == wanted_len &&
            bytes_equal(g_index + at, wanted, name_len)) {
            *offset = data_offset;
            *size = data_size;
            if (wanted_len < sizeof(g_index_cached_name)) {
                for (uint32_t i = 0u; i < wanted_len; i++)
                    g_index_cached_name[i] = wanted[i];
                g_index_cached_name[wanted_len] = '\0';
                g_index_cached_name_length = wanted_len;
                g_index_cached_offset = data_offset;
                g_index_cached_size = data_size;
                g_index_cache_valid = 1;
            }
            return 1;
        }
        at += name_len;
    }
    return 0;
}

int qwen_runtime_validate_indexed_slice(const char *name,
                                        uint64_t payload_base,
                                        uint64_t slice_offset,
                                        uint64_t slice_size,
                                        uint64_t *absolute_offset)
{
    uint64_t tensor_offset, tensor_size;
    if (!name || !absolute_offset) { return QWEN_INDEX_MALFORMED; }
    int found = index_find(name, &tensor_offset, &tensor_size);
    if (found < 0) return QWEN_INDEX_MALFORMED;
    if (found == 0) return QWEN_INDEX_NOT_FOUND;
    if (slice_offset > tensor_size || slice_size > tensor_size - slice_offset)
        return QWEN_INDEX_SLICE_OUT_OF_RANGE;
    if (tensor_offset > UINT64_MAX - slice_offset ||
        payload_base > UINT64_MAX - tensor_offset - slice_offset)
        return QWEN_INDEX_OFFSET_UNREPRESENTABLE;
    uint64_t result = payload_base + tensor_offset + slice_offset;
    if (result > UINT32_MAX || slice_size > UINT32_MAX - result)
        return QWEN_INDEX_OFFSET_UNREPRESENTABLE;
    *absolute_offset = result;
    return QWEN_INDEX_OK;
}

static int is_space(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int token_at(const uint8_t *p, uint32_t n, uint32_t i,
                    const char *token)
{
    uint32_t k = 0;
    while (token[k]) {
        if (i + k >= n || p[i + k] != (uint8_t)token[k]) { return 0; }
        k++;
    }
    return 1;
}

static int contains_token(const uint8_t *p, uint32_t n, const char *token)
{
    for (uint32_t i = 0; i < n; i++) {
        if (token_at(p, n, i, token)) { return 1; }
    }
    return 0;
}

static int skip_to(const uint8_t *p, uint32_t n, uint32_t *at, uint8_t wanted)
{
    while (*at < n && p[*at] != wanted) { (*at)++; }
    return *at < n;
}

static int parse_u64(const uint8_t *p, uint32_t n, uint32_t *at, uint64_t *out)
{
    uint64_t v = 0;
    uint32_t digits = 0;
    while (*at < n && p[*at] >= '0' && p[*at] <= '9') {
        uint64_t d = (uint64_t)(p[*at] - '0');
        if (v > (UINT64_MAX - d) / 10u) { return 0; }
        v = v * 10u + d;
        (*at)++;
        digits++;
    }
    if (digits == 0) { return 0; }
    *out = v;
    return 1;
}

/*
 * Inspect the bounded JSON header without a general JSON dependency. The
 * offsets are the safetensors payload offsets, so the smallest one lets the
 * self-test reach a real tensor without walking the 1.2 GiB file.
 */
static int inspect_header(uint32_t n, uint32_t *dtypes, uint64_t *first,
                          uint64_t *tensor_size)
{
    uint32_t dtype_count = 0;
    uint32_t offset_count = 0;
    uint64_t low = UINT64_MAX;
    uint64_t low_end = 0;

    for (uint32_t i = 0; i < n; i++) {
        if (token_at(g_header, n, i, "\"dtype\"")) {
            uint32_t j = i + 7u;
            while (j < n && is_space(g_header[j])) { j++; }
            if (j >= n || g_header[j++] != ':') { return 0; }
            while (j < n && is_space(g_header[j])) { j++; }
            if (j + 5u >= n || g_header[j++] != '"') { return 0; }
            if (j + 4u > n || !token_at(g_header, n, j, "BF16")) {
                return 0;
            }
            j += 4u;
            if (j >= n || g_header[j] != '"') { return 0; }
            dtype_count++;
            i = j;
        } else if (token_at(g_header, n, i, "\"data_offsets\"")) {
            uint32_t j = i + 14u;
            if (!skip_to(g_header, n, &j, '[')) { return 0; }
            j++;
            while (j < n && is_space(g_header[j])) { j++; }
            uint64_t begin, end;
            if (!parse_u64(g_header, n, &j, &begin)) { return 0; }
            while (j < n && is_space(g_header[j])) { j++; }
            if (j >= n || g_header[j++] != ',') { return 0; }
            while (j < n && is_space(g_header[j])) { j++; }
            if (!parse_u64(g_header, n, &j, &end) || end < begin) { return 0; }
            if (begin < low) {
                low = begin;
                low_end = end;
            }
            offset_count++;
        }
    }
    if (dtype_count == 0u || dtype_count != offset_count || low == UINT64_MAX) {
        return 0;
    }
    *dtypes = dtype_count;
    *first = low;
    *tensor_size = low_end - low;
    return 1;
}

static int config_is_qwen3(void)
{
    uint32_t n = 0;
    int fd = open_ro("/CONFIG.JSN");
    if (fd < 0) { return 0; }
    while (n < CONFIG_MAX) {
        int64_t got;
        uint32_t want = CONFIG_MAX - n;
        if (want > sizeof(g_io)) { want = sizeof(g_io); }
        __asm__ volatile("int $0x80" : "=a"(got)
                         : "a"(SC_FILE_READ), "D"((uint64_t)fd),
                           "S"(g_config + n), "d"(want)
                         : "memory");
        if (got <= 0 || (uint64_t)got > want) { break; }
        n += (uint32_t)got;
        if ((uint32_t)got < want) { break; }
    }
    close_fd(fd);
    if (n == CONFIG_MAX) { return 0; }
    return contains_token(g_config, n, "\"model_type\"") &&
           contains_token(g_config, n, "\"qwen3\"") &&
           contains_token(g_config, n, "\"dtype\"") &&
           contains_token(g_config, n, "\"bfloat16\"");
}

int qwen_runtime_probe(void)
{
    print("[qwen] bounded native package probe: /MODEL.BF1\n");
    if (!config_is_qwen3()) {
        print("[qwen] CONFIG.JSN missing/truncated or not Qwen3 metadata\n");
    } else {
        print("[qwen] CONFIG.JSN identifies the packaged Qwen3 architecture\n");
    }

    int fd = open_ro("/MODEL.BF1");
    if (fd < 0) {
        print("[qwen] MODEL.BF1 open failed: ");
        print_i64(fd);
        print(" (no inference attempted)\n");
        return 0;
    }

    uint8_t prefix[8];
    if (!read_exact(fd, prefix, sizeof(prefix))) {
        print("[qwen] safetensors header length read failed\n");
        close_fd(fd);
        return 0;
    }
    uint64_t header_len64 = le64(prefix);
    if (header_len64 == 0u || header_len64 > HEADER_MAX) {
        print("[qwen] header length is outside the bounded loader limit: ");
        print_u64(header_len64);
        print("\n");
        close_fd(fd);
        return 0;
    }
    uint32_t header_len = (uint32_t)header_len64;
    if (!read_exact(fd, g_header, header_len)) {
        print("[qwen] safetensors JSON header is truncated\n");
        close_fd(fd);
        return 0;
    }

    uint32_t tensors;
    uint64_t first_offset, tensor_size;
    if (!inspect_header(header_len, &tensors, &first_offset, &tensor_size)) {
        print("[qwen] header is not an all-BF16 safetensors package\n");
        close_fd(fd);
        return 0;
    }
    print("[qwen] safetensors header bytes=");
    print_u64(header_len);
    print(" tensors=");
    print_u64(tensors);
    print(" first_payload_offset=");
    print_u64(first_offset);
    print(" first_tensor_bytes=");
    print_u64(tensor_size);
    print("\n");

    if (first_offset > MAX_SKIP) {
        print("[qwen] first tensor is beyond bounded sequential-read budget: ");
        print_u64(first_offset);
        print("\n");
        close_fd(fd);
        return 0;
    }
    if (!discard_exact(fd, first_offset)) {
        print("[qwen] tensor payload could not be reached by sequential VFS reads\n");
        close_fd(fd);
        return 0;
    }
    uint32_t want = tensor_size < TENSOR_BYTES ? (uint32_t)tensor_size : TENSOR_BYTES;
    uint8_t sample[TENSOR_BYTES];
    if (want == 0u || !read_exact(fd, sample, want)) {
        print("[qwen] first BF16 tensor has no readable payload\n");
        close_fd(fd);
        return 0;
    }
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t i = 0; i < want; i++) {
        hash ^= sample[i];
        hash *= 1099511628211ull;
    }
    print("[qwen] real BF16 tensor prefix bytes=");
    print_u64(want);
    print(" fnv1a64=0x");
    char hex[17];
    for (int i = 15; i >= 0; i--) {
        uint32_t d = (uint32_t)(hash & 0xfu);
        hex[i] = (char)(d < 10u ? '0' + d : 'a' + d - 10u);
        hash >>= 4;
    }
    hex[16] = '\0';
    print(hex);
    print("\n");
    uint64_t indexed_offset, indexed_size;
    const char *indexed_name = "model.layers.0.input_layernorm.weight";
    uint64_t indexed_absolute;
    uint32_t real_elements = 0u;
    uint32_t real_bytes = 0u;
    if (index_find(indexed_name, &indexed_offset, &indexed_size) > 0 &&
        (indexed_size & 1u) == 0u && indexed_size >= 2u) {
        uint64_t available = indexed_size / 2u;
        real_elements = available > QWEN_RUNTIME_MAX_ELEMENTS ?
                        QWEN_RUNTIME_MAX_ELEMENTS : (uint32_t)available;
        real_bytes = real_elements * 2u;
    }
    if (real_bytes != 0u &&
        qwen_runtime_validate_indexed_slice(indexed_name,
                                             8u + (uint64_t)header_len,
                                             0u, real_bytes,
                                             &indexed_absolute) == QWEN_INDEX_OK &&
        seek_fd(fd, indexed_absolute) &&
        read_exact(fd, g_real_weight, real_bytes)) {
        uint64_t indexed_hash = 1469598103934665603ull;
        for (uint32_t i = 0; i < real_bytes; i++) {
            indexed_hash ^= g_real_weight[i];
            indexed_hash *= 1099511628211ull;
        }
        print("[qwen] MODEL.IDX resolved ");
        print(indexed_name);
        print(" bytes=");
        print_u64(indexed_size);
        print(" prefix_elements=");
        print_u64(real_elements);
        print(" prefix_fnv1a64=0x");
        for (int i = 15; i >= 0; i--) {
            uint32_t d = (uint32_t)(indexed_hash & 0xfu);
            hex[i] = (char)(d < 10u ? '0' + d : 'a' + d - 10u);
            indexed_hash >>= 4;
        }
        print(hex);
        print("\n");
        if (qwen_runtime_bf16_rmsnorm(g_real_weight, g_real_weight,
                                       real_elements, 1, g_real_norm)) {
            print("[qwen] REAL WEIGHT ARITHMETIC PASS: BF16/RMSNorm elements=");
            print_u64(real_elements);
            print(" output0_q16=");
            print_i64(g_real_norm[0]);
            print("\n");
        } else {
            print("[qwen] REAL WEIGHT ARITHMETIC FAIL: BF16/RMSNorm rejected prefix\n");
        }
    } else {
        print("[qwen] MODEL.IDX unavailable or indexed tensor read failed\n");
    }
    close_fd(fd);
    if (qwen_runtime_resident_load() != QWEN_RESIDENT_CHUNKED) {
        print("[qwen] RESIDENT MODEL LOAD FAIL: complete 28-layer tensor set "
              "is unavailable\n");
        return 0;
    }
    int32_t q_projection;
    int32_t k_projection;
    int32_t v_projection;
    int hidden_ok = qwen_runtime_stream_bf16(
        "model.embed_tokens.weight", 0u, QWEN_RUNTIME_HIDDEN_ELEMENTS,
        projection_hidden_chunk, 0) == QWEN_STREAM_OK;
    int projections_ok = hidden_ok &&
        qwen_runtime_stream_projection_dot(
            "model.layers.0.self_attn.q_proj.weight", 0u,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, g_projection_hidden,
            &q_projection) == QWEN_STREAM_OK &&
        qwen_runtime_stream_projection_dot(
            "model.layers.0.self_attn.k_proj.weight", 0u,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, g_projection_hidden,
            &k_projection) == QWEN_STREAM_OK &&
        qwen_runtime_stream_projection_dot(
            "model.layers.0.self_attn.v_proj.weight", 0u,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, g_projection_hidden,
            &v_projection) == QWEN_STREAM_OK;
    if (projections_ok) {
        print("[qwen] REAL PROJECTION PASS rows=layer0.q_proj[0],layer0.k_proj[0],layer0.v_proj[0]");
        print(" columns=");
        print_u64(QWEN_RUNTIME_HIDDEN_ELEMENTS);
        print(" q0_q16=");
        print_i64(q_projection);
        print(" k0_q16=");
        print_i64(k_projection);
        print(" v0_q16=");
        print_i64(v_projection);
        print("\n");
    } else {
        print("[qwen] REAL PROJECTION FAIL (bounded embedding/projection stream)\n");
    }
#if QWEN_RUNTIME_BOOT_DIAGNOSTICS
    int32_t ffn_output;
    if (hidden_ok && qwen_runtime_stream_ffn_swiglu(
            g_projection_hidden, &ffn_output) == QWEN_STREAM_OK) {
        print("[qwen] REAL FFN PASS width=");
        print_u64(QWEN_RUNTIME_FFN_ELEMENTS);
        print(" layer0.silu(gate_proj)*up_proj -> down_proj[0] q16=");
        print_i64(ffn_output);
        print("\n");
    } else {
        print("[qwen] REAL FFN FAIL (bounded 3072-wide SwiGLU stream)\n");
    }
    if (hidden_ok && qwen_runtime_stream_transformer_gate(
            g_projection_hidden, g_transformer_output) == QWEN_STREAM_OK) {
        print("[qwen] REAL TRANSFORMER PASS one-token layer0 QKV+QK_NORM+ROPE+GQA+KV_CACHE+RESIDUAL\n");
    } else {
        print("[qwen] REAL TRANSFORMER FAIL (bounded one-token attention gate)\n");
    }
#else
    print("[qwen] startup diagnostics deferred: full FFN/attention runs on native request\n");
#endif
    print("[qwen] LOAD SELF-TEST OK (metadata + sequential real weight read)\n");
    print("[qwen] PROBE COMPLETE: INFERENCE NOT CLAIMED by this layer-0 diagnostic; full execution requires the bounded all-layer/tokenizer APIs\n");
    return 1;
}

/* Phase 3 proof gate: integer BF16 emulation keeps this freestanding and
 * deterministic on a CPU where SSE/FPU are intentionally disabled. */
static int32_t sat_i32(int64_t v)
{
    if (v > INT32_MAX) return INT32_MAX;
    if (v < INT32_MIN) return INT32_MIN;
    return (int32_t)v;
}

static int32_t bf16_to_q16_scalar(uint16_t bits)
{
    uint32_t exponent = (bits >> 7) & 0xffu;
    uint32_t fraction = bits & 0x7fu;
    int negative = (bits & 0x8000u) != 0u;

    /* NaN is rejected as zero; infinity saturates in its signed direction. */
    if (exponent == 0xffu) {
        if (fraction != 0u) return 0;
        return negative ? INT32_MIN : INT32_MAX;
    }
    /* Subnormals and normal exponents below 111 truncate to zero in Q16.16. */
    if (exponent < 111u) return 0;
    /* Exponents above 141 exceed the signed Q16.16 range for every mantissa. */
    if (exponent > 141u) return negative ? INT32_MIN : INT32_MAX;

    int32_t magnitude = (int32_t)(128u + fraction);
    int shift = (int)exponent - 118;
    if (shift >= 0)
        magnitude <<= shift;
    else
        magnitude >>= -shift;
    return negative ? -magnitude : magnitude;
}

static int32_t g_bf16_q16_table[UINT16_MAX + 1u];
static volatile uint32_t g_bf16_q16_table_state;

static void bf16_q16_table_ensure(void)
{
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&g_bf16_q16_table_state, &expected, 1u,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (uint32_t bits = 0u; bits <= UINT16_MAX; bits++)
            g_bf16_q16_table[bits] = bf16_to_q16_scalar((uint16_t)bits);
        __atomic_store_n(&g_bf16_q16_table_state, 2u, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&g_bf16_q16_table_state, __ATOMIC_ACQUIRE) != 2u)
        __asm__ volatile("pause");
}

int32_t qwen_runtime_bf16_to_q16(uint16_t bits)
{
    if (__atomic_load_n(&g_bf16_q16_table_state, __ATOMIC_ACQUIRE) == 2u)
        return g_bf16_q16_table[bits];
    bf16_q16_table_ensure();
    return g_bf16_q16_table[bits];
}

/* Bulk kernels call bf16_q16_table_ensure() once before entering their hot
 * loops.  Keeping the table lookup separate from the public checked helper
 * avoids an atomic state load and an out-of-line call for every MAC. */
static inline int32_t bf16_q16_lookup(uint16_t bits)
{
    return g_bf16_q16_table[bits];
}

static uint16_t fixture_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static int32_t q16_mul(int32_t a, int32_t b)
{
    return sat_i32(((int64_t)a * (int64_t)b) >> 16);
}

static uint16_t fixture_le16(const uint8_t *p);

static int g_model_fd = -1;
static uint64_t g_model_payload_start;
static uint64_t g_model_cursor;
static int g_model_cursor_valid;
/* The full 1.2 GiB package cannot fit in the bounded guest address space.
 * This is the resident layer-loading window. It is deliberately shared by
 * all tensor consumers so a sequential matrix pass reads each window once. */
static uint8_t g_resident_chunk[QWEN_RUNTIME_RESIDENT_CHUNK_BYTES];
static const uint8_t *g_resident_chunk_data;
static char g_resident_name[96];
static uint64_t g_resident_tensor_offset;
static uint64_t g_resident_tensor_size;
static uint64_t g_resident_chunk_offset;
static uint32_t g_resident_chunk_length;
static int g_resident_state;
static uint32_t g_resident_tensor_count;

/*
 * FULLY-RESIDENT model image. On a modern VM (>=4 GiB) the whole 1.19 GB BF16
 * package fits in RAM, so we read it ONCE at load and serve every weight from
 * this buffer instead of re-seeking MODEL.BF1 on the FAT16 disk per token — the
 * single biggest inference speed lever (minutes/token -> seconds/token). Backed
 * by demand-paged BSS: only the bytes actually read become resident frames, and
 * the one-time full read touches all of them so they stay resident boot->exit.
 * If the file is larger than this bound, we fall back to the chunked disk path.
 */
#define QWEN_MODEL_RAM_MAX (1300u * 1024u * 1024u)   /* covers the 1.19 GB pkg */
static uint8_t g_model_ram[QWEN_MODEL_RAM_MAX];

/*
 * Full-resident RAM load (read the whole 1.19GB package into g_model_ram once, so
 * per-token weight access is a RAM copy, not a disk read) is the ONLY mode fast
 * enough for interactive chat. But it needs ~1.3GB free for g_model_ram ON TOP of
 * this service's ~2GB .bss — i.e. a guest with ~4GB it can actually touch. On a
 * host that can't supply that (measured: a 7.7GB Windows box gives QEMU/VBox too
 * little), the load attempt demand-pages 1.3GB it can't back and thrashes into an
 * OOM (the "PT NULL" fault-storm). So it DEFAULTS OFF: the service streams weights
 * per-op through the chunked path, which is correct and now DMA-backed — slower
 * per token, but it boots and runs on modest RAM. Flip to 1 on a box with >=~6GB
 * of headroom to get the fast path. ponytail: a build flag, not RAM autodetection
 * — userspace has no clean free-frame query, and the deploy RAM is known per box.
 */
#ifndef QWEN_ENABLE_FULL_RESIDENT
#define QWEN_ENABLE_FULL_RESIDENT 0
#endif
static uint64_t g_model_ram_len;      /* bytes of MODEL.BF1 held in g_model_ram */
static int g_model_fully_resident;    /* 1 once the whole file is in g_model_ram */
/* A single real embedding row (token 0) is the bounded Phase 3 hidden input.
 * It is never treated as tokenization or an inference result. */
static int projection_hidden_chunk(uint32_t element_offset, const uint8_t *bytes,
                                   uint32_t elements, void *context)
{
    (void)context;
    if (!bytes || element_offset > QWEN_RUNTIME_HIDDEN_ELEMENTS ||
        elements > QWEN_RUNTIME_HIDDEN_ELEMENTS - element_offset)
        return 0;
    for (uint32_t i = 0; i < elements; i++) {
        g_projection_hidden[(element_offset + i) * 2u] = bytes[i * 2u];
        g_projection_hidden[(element_offset + i) * 2u + 1u] = bytes[i * 2u + 1u];
    }
    return 1;
}

static int model_payload_base(int fd, uint64_t *base)
{
    uint8_t prefix[8];
    uint64_t header_len;
    if (!base || !read_exact(fd, prefix, sizeof(prefix))) return 0;
    header_len = le64(prefix);
    if (header_len == 0u || header_len > HEADER_MAX ||
        !read_exact(fd, g_header, (uint32_t)header_len) ||
        header_len > UINT64_MAX - 8u) return 0;
    *base = 8u + header_len;
    return 1;
}

static void resident_copy_name(const char *name)
{
    uint32_t i = 0u;
    while (name[i] && i + 1u < sizeof(g_resident_name)) {
        g_resident_name[i] = name[i];
        i++;
    }
    g_resident_name[i] = '\0';
}

static int resident_name_equal(const char *name)
{
    uint32_t i = 0u;
    if (!name) return 0;
    while (name[i] || g_resident_name[i]) {
        if (name[i] != g_resident_name[i]) return 0;
        i++;
    }
    return 1;
}

static int resident_require_tensor(const char *name)
{
    uint64_t offset;
    uint64_t size;
    int found = index_find(name, &offset, &size);
    if (found != 1 || (size & 1u) != 0u || size == 0u) return 0;
    g_resident_tensor_count++;
    return 1;
}

static void resident_layer_name(char *dst, uint32_t layer,
                                const char *suffix)
{
    static const char prefix[] = "model.layers.";
    uint32_t at = 0u;
    uint32_t div = 1u;
    uint32_t digits = 1u;
    uint32_t value = layer;
    while (prefix[at]) {
        dst[at] = prefix[at];
        at++;
    }
    while (value >= 10u) {
        value /= 10u;
        div *= 10u;
        digits++;
    }
    while (digits-- != 0u) {
        dst[at++] = (char)('0' + (layer / div) % 10u);
        div = div == 1u ? 1u : div / 10u;
    }
    while (*suffix) dst[at++] = *suffix++;
    dst[at] = '\0';
}

/*
 * Read the entire MODEL.BF1 file into g_model_ram once. On success every later
 * weight read is a RAM copy, not a FAT16 seek+read. Reads from file offset 0 so
 * a file-absolute offset indexes g_model_ram directly. Best-effort: if the file
 * is larger than the buffer or a read fails, leaves g_model_fully_resident = 0
 * and the caller keeps the chunked disk path (correct, just slower).
 */
/* ponytail: only called under QWEN_ENABLE_FULL_RESIDENT (off by default — the
 * deferred full-RAM load optimization), so it is intentionally unused in the
 * normal chunked build. */
static void resident_load_full(void) __attribute__((unused));
static void resident_load_full(void)
{
    if (g_model_fully_resident || g_model_fd < 0) return;
    if (!seek_fd(g_model_fd, 0)) return;
    uint64_t total = 0u;
    for (;;) {
        if (total >= QWEN_MODEL_RAM_MAX) {
            /* File exceeds the resident buffer — abandon full residency. */
            g_model_cursor_valid = 0;
            return;
        }
        uint64_t room = QWEN_MODEL_RAM_MAX - total;
        uint32_t want = room > 262144u ? 262144u : (uint32_t)room;   /* 256 KiB */
        int64_t n;
        __asm__ volatile("int $0x80" : "=a"(n)
                         : "a"(SC_FILE_READ), "D"((uint64_t)g_model_fd),
                           "S"(g_model_ram + total), "d"(want)
                         : "memory");
        if (n < 0 || (uint64_t)n > want) { g_model_cursor_valid = 0; return; }
        if (n == 0) break;                        /* EOF */
        total += (uint64_t)n;
    }
    g_model_ram_len = total;
    g_model_fully_resident = 1;
    g_model_cursor_valid = 0;                     /* fd cursor no longer tracked */
    print("[qwen] model FULLY RESIDENT in RAM: bytes=");
    print_u64(total);
    print(" (weights served from RAM, no per-token disk reads)\n");
}

int qwen_runtime_resident_load(void)
{
    char name[96];
    uint64_t payload_base;
    static const char *const suffixes[] = {
        ".input_layernorm.weight",
        ".self_attn.q_norm.weight",
        ".self_attn.k_norm.weight",
        ".self_attn.q_proj.weight",
        ".self_attn.k_proj.weight",
        ".self_attn.v_proj.weight",
        ".self_attn.o_proj.weight",
        ".post_attention_layernorm.weight",
        ".mlp.gate_proj.weight",
        ".mlp.up_proj.weight",
        ".mlp.down_proj.weight"
    };

    if (g_resident_state != QWEN_RESIDENT_UNINITIALIZED)
        return g_resident_state > 0 ? QWEN_RESIDENT_CHUNKED :
                                      QWEN_RESIDENT_FAILED;
    if (QWEN_RUNTIME_RESIDENT_CHUNK_BYTES > QWEN_RUNTIME_STATIC_WORKSPACE_BYTES) {
        g_resident_state = QWEN_RESIDENT_FAILED;
        return QWEN_RESIDENT_FAILED;
    }
    if (read_index() == 0u) {
        g_resident_state = QWEN_RESIDENT_FAILED;
        return QWEN_RESIDENT_FAILED;
    }
    if (!resident_require_tensor("model.embed_tokens.weight") ||
        !resident_require_tensor("model.norm.weight")) {
        g_resident_state = QWEN_RESIDENT_FAILED;
        return QWEN_RESIDENT_FAILED;
    }
    for (uint32_t layer = 0u; layer < QWEN_RUNTIME_LAYER_COUNT; layer++) {
        for (uint32_t s = 0u; s < sizeof(suffixes) / sizeof(suffixes[0]);
             s++) {
            resident_layer_name(name, layer, suffixes[s]);
            if (!resident_require_tensor(name)) {
                print("[qwen] resident model missing tensor ");
                print(name);
                print("\n");
                g_resident_state = QWEN_RESIDENT_FAILED;
                return QWEN_RESIDENT_FAILED;
            }
        }
    }
    if (g_model_fd < 0) {
        int fd = open_ro("/MODEL.BF1");
        if (fd < 0 || !model_payload_base(fd, &payload_base)) {
            if (fd >= 0) close_fd(fd);
            g_resident_state = QWEN_RESIDENT_FAILED;
            return QWEN_RESIDENT_FAILED;
        }
        g_model_fd = fd;
        g_model_payload_start = payload_base;
        g_model_cursor_valid = 0;
    }
    g_resident_chunk_length = 0u;
    g_resident_state = QWEN_RESIDENT_CHUNKED;
#if QWEN_ENABLE_FULL_RESIDENT
    /* Try to pull the whole package into RAM. Falls back to chunked on failure.
     * Off by default — see QWEN_ENABLE_FULL_RESIDENT: needs ~4GB of touchable
     * guest RAM, and the attempt OOM-thrashes on a host that can't supply it. */
    resident_load_full();
#endif
    print("[qwen] resident model mode=");
    print(g_model_fully_resident ? "FULLY-RESIDENT" : "chunked");
    print(" layers=");
    print_u64(QWEN_RUNTIME_LAYER_COUNT);
    print(" tensors=");
    print_u64(g_resident_tensor_count);
    print(" chunk_bytes=");
    print_u64(QWEN_RUNTIME_RESIDENT_CHUNK_BYTES);
    print(g_model_fully_resident ? " full_package=in_ram\n" : " full_package=not_fit\n");
    return QWEN_RESIDENT_CHUNKED;
}

int qwen_runtime_resident_status(void)
{
    return g_resident_state;
}

static int resident_read_window(const char *name, uint64_t tensor_offset,
                                uint64_t tensor_size, uint64_t byte_offset,
                                uint32_t bytes)
{
    uint64_t absolute;
    uint64_t aligned;
    uint64_t available;
    uint32_t length;
    if (qwen_runtime_resident_load() != QWEN_RESIDENT_CHUNKED ||
        !name || bytes == 0u || byte_offset > tensor_size ||
        (uint64_t)bytes > tensor_size - byte_offset)
        return QWEN_STREAM_IO;
    available = (uint64_t)g_resident_chunk_length;
    if (resident_name_equal(name) &&
        byte_offset >= g_resident_chunk_offset &&
        (uint64_t)byte_offset + bytes <=
            g_resident_chunk_offset + available)
        return QWEN_STREAM_OK;
    aligned = byte_offset & ~(uint64_t)(QWEN_RUNTIME_RESIDENT_CHUNK_BYTES - 1u);
    length = QWEN_RUNTIME_RESIDENT_CHUNK_BYTES;
    if (aligned > tensor_size) return QWEN_STREAM_LIMIT;
    if (tensor_size - aligned > UINT32_MAX)
        return QWEN_STREAM_OFFSET;
    if ((uint64_t)length > tensor_size - aligned)
        length = (uint32_t)(tensor_size - aligned);
    if (tensor_offset > UINT64_MAX - aligned ||
        g_model_payload_start > UINT64_MAX - tensor_offset - aligned)
        return QWEN_STREAM_OFFSET;
    absolute = g_model_payload_start + tensor_offset + aligned;
    if (absolute > UINT32_MAX || (uint64_t)length > UINT32_MAX - absolute)
        return QWEN_STREAM_OFFSET;
    if (g_model_fully_resident) {
        /* Serve directly from the resident RAM image — no disk touch or copy. */
        if ((uint64_t)absolute + length > g_model_ram_len)
            return QWEN_STREAM_IO;
        g_resident_chunk_data = g_model_ram + absolute;
    } else {
        if (!g_model_cursor_valid || g_model_cursor != absolute) {
            if (!seek_fd(g_model_fd, absolute)) {
                g_model_cursor_valid = 0;
                return QWEN_STREAM_IO;
            }
        }
        if (!read_exact(g_model_fd, g_resident_chunk, length)) {
            g_model_cursor_valid = 0;
            return QWEN_STREAM_IO;
        }
        g_resident_chunk_data = g_resident_chunk;
        g_model_cursor = absolute + length;
        g_model_cursor_valid = 1;
    }
    resident_copy_name(name);
    g_resident_tensor_offset = tensor_offset;
    g_resident_tensor_size = tensor_size;
    g_resident_chunk_offset = aligned;
    g_resident_chunk_length = length;
    return QWEN_STREAM_OK;
}

/* Return a direct pointer into the full-resident model image for one tensor
 * slice.  The normal callback path is still required for the bounded chunked
 * profile, but the full-resident profile used for interactive inference should
 * not pay a function-pointer callback, resident-window check, and offset
 * calculation for every projection row.  The returned pointer is borrowed for
 * the duration of the caller and is never retained across a model reload. */
static int resident_full_slice(const char *name, uint64_t element_offset,
                               uint32_t elements, const uint8_t **out)
{
    uint64_t tensor_offset;
    uint64_t tensor_size;
    uint64_t byte_offset;
    uint64_t byte_count;
    uint64_t absolute;
    int found;

    if (!name || !out || elements == 0u)
        return QWEN_STREAM_BAD_ARGUMENT;
    if (qwen_runtime_resident_load() != QWEN_RESIDENT_CHUNKED)
        return QWEN_STREAM_IO;
    if (!g_model_fully_resident)
        return QWEN_STREAM_UNSUPPORTED;
    if (element_offset > UINT64_MAX / 2u)
        return QWEN_STREAM_LIMIT;

    /* Reuse the tensor metadata already associated with the resident window.
     * This is the hot path: consecutive rows of a projection use the same
     * tensor name, so no index scan is needed after the first row. */
    if (resident_name_equal(name) && g_resident_tensor_size != 0u) {
        tensor_offset = g_resident_tensor_offset;
        tensor_size = g_resident_tensor_size;
    } else {
        found = index_find(name, &tensor_offset, &tensor_size);
        if (found < 0) return QWEN_STREAM_MALFORMED;
        if (found == 0) return QWEN_STREAM_NOT_FOUND;
        resident_copy_name(name);
        g_resident_tensor_offset = tensor_offset;
        g_resident_tensor_size = tensor_size;
    }

    byte_offset = element_offset * 2u;
    byte_count = (uint64_t)elements * 2u;
    if ((tensor_size & 1u) != 0u || byte_offset > tensor_size ||
        byte_count > tensor_size - byte_offset)
        return QWEN_STREAM_LIMIT;
    if (tensor_offset > UINT64_MAX - byte_offset ||
        g_model_payload_start > UINT64_MAX - tensor_offset - byte_offset)
        return QWEN_STREAM_OFFSET;
    absolute = g_model_payload_start + tensor_offset + byte_offset;
    if (absolute > g_model_ram_len ||
        byte_count > g_model_ram_len - absolute)
        return QWEN_STREAM_IO;
    *out = g_model_ram + absolute;
    return QWEN_STREAM_OK;
}

static int stream_bf16_limited(const char *name, uint64_t element_offset,
                               uint32_t elements, uint32_t limit,
                               qwen_runtime_bf16_chunk_fn fn, void *context)
{
    uint64_t tensor_offset, tensor_size;
    uint64_t byte_offset, byte_count;
    uint32_t request_bytes = 0u;
    if (!name || !fn || elements == 0u) return QWEN_STREAM_BAD_ARGUMENT;
    if (elements > limit)
        return QWEN_STREAM_LIMIT;
    /* element_offset is uint64_t and can overflow when doubled to a byte
     * offset; elements is uint32_t so (uint64_t)elements*2 always fits. */
    if (element_offset > UINT64_MAX / 2u)
        return QWEN_STREAM_LIMIT;
    int found = index_find(name, &tensor_offset, &tensor_size);
    if (found < 0) return QWEN_STREAM_MALFORMED;
    if (found == 0) return QWEN_STREAM_NOT_FOUND;
    byte_offset = element_offset * 2u;
    byte_count = (uint64_t)elements * 2u;
    if ((tensor_size & 1u) != 0u || byte_offset > tensor_size ||
        byte_count > tensor_size - byte_offset)
        return QWEN_STREAM_LIMIT;
    if (qwen_runtime_resident_load() != QWEN_RESIDENT_CHUNKED)
        return QWEN_STREAM_IO;
    while (byte_count != 0u) {
        uint64_t cached_end = g_resident_chunk_offset +
                              (uint64_t)g_resident_chunk_length;
        uint32_t window;
        if (!resident_name_equal(name) ||
            g_resident_tensor_offset != tensor_offset ||
            g_resident_tensor_size != tensor_size ||
            byte_offset < g_resident_chunk_offset ||
            byte_offset >= cached_end) {
            int resident_result = resident_read_window(
                name, tensor_offset, tensor_size, byte_offset,
                (uint32_t)byte_count);
            if (resident_result != QWEN_STREAM_OK) {
                runtime_stage("resident model window read failed",
                              resident_result);
                return resident_result;
            }
            cached_end = g_resident_chunk_offset +
                         (uint64_t)g_resident_chunk_length;
        }
        if (byte_offset >= cached_end) return QWEN_STREAM_LIMIT;
        window = (uint32_t)(cached_end - byte_offset);
        if ((uint64_t)window > byte_count) window = (uint32_t)byte_count;
        if ((window & 1u) != 0u) window--;
        if (window == 0u || !g_resident_chunk_data)
            return QWEN_STREAM_LIMIT;
        for (uint32_t delivered = 0u; delivered < window;
             delivered += QWEN_RUNTIME_STREAM_CHUNK_BYTES) {
            uint32_t chunk = window - delivered;
            if (chunk > QWEN_RUNTIME_STREAM_CHUNK_BYTES)
                chunk = QWEN_RUNTIME_STREAM_CHUNK_BYTES;
            const uint8_t *data = g_resident_chunk_data +
                (uint32_t)(byte_offset - g_resident_chunk_offset) + delivered;
            if (!fn((request_bytes + delivered) / 2u,
                    data, chunk / 2u, context)) {
                runtime_stage("model callback failed", QWEN_STREAM_IO);
                return QWEN_STREAM_IO;
            }
        }
        byte_offset += window;
        byte_count -= window;
        request_bytes += window;
    }
    return QWEN_STREAM_OK;
}

int qwen_runtime_stream_bf16(const char *name, uint64_t element_offset,
                             uint32_t elements, qwen_runtime_bf16_chunk_fn fn,
                             void *context)
{
    bf16_q16_table_ensure();
    return stream_bf16_limited(name, element_offset, elements,
                               QWEN_RUNTIME_HIDDEN_ELEMENTS, fn, context);
}

struct projection_dot_context {
    const uint8_t *hidden;
    uint32_t capacity;
    int64_t sum;
};

/* Each dot term is a saturated int32 and at most 32768 terms are accumulated,
 * so int64 cannot overflow; avoid a saturating branch for every MAC. */
static int projection_dot_chunk(uint32_t element_offset, const uint8_t *bytes,
                                uint32_t elements, void *opaque)
{
    struct projection_dot_context *ctx = (struct projection_dot_context *)opaque;
    int64_t sums[4] = {0, 0, 0, 0};
    bf16_q16_table_ensure();
    if (!ctx || !ctx->hidden || element_offset > ctx->capacity ||
        elements > ctx->capacity - element_offset)
        return 0;
    uint32_t i = 0u;
    for (; i + 3u < elements; i += 4u) {
        sums[0] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + i * 2u)),
            bf16_q16_lookup(
                fixture_le16(ctx->hidden + (element_offset + i) * 2u)));
        sums[1] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + (i + 1u) * 2u)),
            bf16_q16_lookup(
                fixture_le16(ctx->hidden + (element_offset + i + 1u) * 2u)));
        sums[2] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + (i + 2u) * 2u)),
            bf16_q16_lookup(
                fixture_le16(ctx->hidden + (element_offset + i + 2u) * 2u)));
        sums[3] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + (i + 3u) * 2u)),
            bf16_q16_lookup(
                fixture_le16(ctx->hidden + (element_offset + i + 3u) * 2u)));
    }
    for (; i < elements; i++)
        sums[0] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + i * 2u)),
            bf16_q16_lookup(
                fixture_le16(ctx->hidden + (element_offset + i) * 2u)));
    ctx->sum += sums[0] + sums[1] + sums[2] + sums[3];
    return 1;
}

int qwen_runtime_stream_projection_dot(const char *name, uint32_t row,
                                       uint32_t columns,
                                       const uint8_t *hidden_bf16,
                                       int32_t *out)
{
    struct projection_dot_context ctx;
    uint64_t start;
    if (!name || !hidden_bf16 || !out || columns == 0u ||
        columns > QWEN_RUNTIME_HIDDEN_ELEMENTS)
        return QWEN_STREAM_BAD_ARGUMENT;
    /* q/k/v rows stay within the token embedding width; wider o_proj rows are
     * handled by the separate q16 projection helper. */
    if ((uint64_t)row > UINT64_MAX / columns ||
        (uint64_t)row * columns > UINT64_MAX / 2u)
        return QWEN_STREAM_LIMIT;
    start = (uint64_t)row * columns;
    ctx.hidden = hidden_bf16;
    ctx.capacity = QWEN_RUNTIME_HIDDEN_ELEMENTS;
    ctx.sum = 0;
    int result = qwen_runtime_stream_bf16(name, start, columns,
                                          projection_dot_chunk, &ctx);
    if (result != QWEN_STREAM_OK) return result;
    *out = sat_i32(ctx.sum);
    return QWEN_STREAM_OK;
}

struct ffn_dot_context {
    const int32_t *vector;
    uint32_t capacity;
    int64_t sum;
};

static int ffn_dot_chunk(uint32_t element_offset, const uint8_t *bytes,
                         uint32_t elements, void *opaque)
{
    struct ffn_dot_context *ctx = (struct ffn_dot_context *)opaque;
    int64_t sums[4] = {0, 0, 0, 0};
    bf16_q16_table_ensure();
    if (!ctx || !ctx->vector || element_offset > ctx->capacity ||
        elements > ctx->capacity - element_offset)
        return 0;
    uint32_t i = 0u;
    for (; i + 3u < elements; i += 4u) {
        sums[0] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + i * 2u)), ctx->vector[element_offset + i]);
        sums[1] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + (i + 1u) * 2u)),
            ctx->vector[element_offset + i + 1u]);
        sums[2] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + (i + 2u) * 2u)),
            ctx->vector[element_offset + i + 2u]);
        sums[3] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + (i + 3u) * 2u)),
            ctx->vector[element_offset + i + 3u]);
    }
    for (; i < elements; i++)
        sums[0] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + i * 2u)), ctx->vector[element_offset + i]);
    ctx->sum += sums[0] + sums[1] + sums[2] + sums[3];
    return 1;
}

/* Direct full-resident Q16 dot product.  Projection and FFN rows are
 * independent, so the resident image can be consumed without entering the
 * generic BF16 callback path for every row.  Returning UNSUPPORTED means only
 * that the model is in chunked mode; callers then use the existing streaming
 * implementation. */
static int resident_full_q16_dot(const char *name, uint64_t element_offset,
                                 uint32_t elements, const int32_t *vector,
                                 int32_t *out)
{
    const uint8_t *bytes = 0;
    int64_t sums[4] = {0, 0, 0, 0};
    int result;
    uint32_t i = 0u;

    if (!vector || !out || elements == 0u)
        return QWEN_STREAM_BAD_ARGUMENT;
    bf16_q16_table_ensure();
    result = resident_full_slice(name, element_offset, elements, &bytes);
    if (result != QWEN_STREAM_OK)
        return result;

    for (; i + 3u < elements; i += 4u) {
        sums[0] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + i * 2u)), vector[i]);
        sums[1] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + (i + 1u) * 2u)), vector[i + 1u]);
        sums[2] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + (i + 2u) * 2u)), vector[i + 2u]);
        sums[3] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + (i + 3u) * 2u)), vector[i + 3u]);
    }
    for (; i < elements; i++)
        sums[0] += q16_mul(bf16_q16_lookup(
            fixture_le16(bytes + i * 2u)), vector[i]);
    *out = sat_i32(sums[0] + sums[1] + sums[2] + sums[3]);
    return QWEN_STREAM_OK;
}

static int q16_cached_dot(const int32_t *weights, uint64_t element_offset,
                          uint32_t elements, const int32_t *vector,
                          int32_t *out)
{
    int64_t sums[4] = {0, 0, 0, 0};
    uint32_t i = 0u;
    if (!weights || !vector || !out || elements == 0u ||
        element_offset > UINT32_MAX ||
        element_offset + elements > UINT32_MAX)
        return QWEN_STREAM_BAD_ARGUMENT;

    for (; i + 3u < elements; i += 4u) {
        sums[0] += q16_mul(weights[element_offset + i], vector[i]);
        sums[1] += q16_mul(weights[element_offset + i + 1u], vector[i + 1u]);
        sums[2] += q16_mul(weights[element_offset + i + 2u], vector[i + 2u]);
        sums[3] += q16_mul(weights[element_offset + i + 3u], vector[i + 3u]);
    }
    for (; i < elements; i++)
        sums[0] += q16_mul(weights[element_offset + i], vector[i]);
    *out = sat_i32(sums[0] + sums[1] + sums[2] + sums[3]);
    return QWEN_STREAM_OK;
}

static int32_t q16_exp_neg(int32_t value);

static int32_t q16_reciprocal_unit(int32_t value)
{
    int32_t reciprocal = 98304 - (value >> 1);
    for (uint32_t i = 0u; i < 3u; i++) {
        int32_t correction = 131072 - q16_mul(value, reciprocal);
        reciprocal = q16_mul(reciprocal, correction);
    }
    return reciprocal;
}

int32_t qwen_runtime_silu_q16(int32_t value)
{
    uint32_t magnitude;
    int32_t exp_negative, reciprocal, sigmoid;
    if (value <= -QWEN_RUNTIME_SOFTMAX_CLAMP_Q16) return 0;
    if (value >= QWEN_RUNTIME_SOFTMAX_CLAMP_Q16) return value;
    magnitude = value < 0 ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
    exp_negative = q16_exp_neg((int32_t)magnitude);
    reciprocal = q16_reciprocal_unit(65536 + exp_negative);
    sigmoid = value >= 0 ? reciprocal :
                           q16_mul(exp_negative, reciprocal);
    return q16_mul(value, sat_i32(sigmoid));
}

static int ffn_row_dot(const char *name, uint32_t row, uint32_t columns,
                       const int32_t *vector, int32_t *out)
{
    uint64_t start;
    int result;
    if (!name || !vector || !out || columns == 0u ||
        columns > QWEN_RUNTIME_FFN_ELEMENTS ||
        (uint64_t)row > UINT64_MAX / columns)
        return QWEN_STREAM_BAD_ARGUMENT;
    start = (uint64_t)row * columns;
    if (start > UINT64_MAX / 2u)
        return QWEN_STREAM_LIMIT;

    result = resident_full_q16_dot(name, start, columns, vector, out);
    if (result != QWEN_STREAM_UNSUPPORTED)
        return result;

    struct ffn_dot_context ctx;
    ctx.vector = vector;
    ctx.capacity = columns;
    ctx.sum = 0;
    result = stream_bf16_limited(
        name, start, columns, QWEN_RUNTIME_FFN_ELEMENTS,
        ffn_dot_chunk, &ctx);
    if (result != QWEN_STREAM_OK) return result;
    *out = sat_i32(ctx.sum);
    return QWEN_STREAM_OK;
}

int qwen_runtime_stream_ffn_swiglu(const uint8_t *hidden_bf16,
                                   int32_t *out)
{
    if (!hidden_bf16 || !out) return QWEN_STREAM_BAD_ARGUMENT;
    for (uint32_t i = 0; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
        g_ffn_hidden[i] = qwen_runtime_bf16_to_q16(
            fixture_le16(hidden_bf16 + i * 2u));

    for (uint32_t row = 0; row < QWEN_RUNTIME_FFN_ELEMENTS; row++) {
        int result = ffn_row_dot("model.layers.0.mlp.gate_proj.weight",
                                 row, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                                 g_ffn_hidden, &g_ffn_gate[row]);
        if (result != QWEN_STREAM_OK) return result;
        result = ffn_row_dot("model.layers.0.mlp.up_proj.weight",
                             row, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                             g_ffn_hidden, &g_ffn_up[row]);
        if (result != QWEN_STREAM_OK) return result;
        g_ffn_activation[row] = q16_mul(qwen_runtime_silu_q16(g_ffn_gate[row]),
                                         g_ffn_up[row]);
    }
    return ffn_row_dot("model.layers.0.mlp.down_proj.weight", 0u,
                       QWEN_RUNTIME_FFN_ELEMENTS, g_ffn_activation, out);
}

int qwen_runtime_bf16_vector_dot(const uint8_t *a, const uint8_t *b,
                                 uint32_t elements, int32_t *out)
{
    int64_t sum = 0;
    if (!a || !b || !out || elements == 0u || elements > QWEN_RUNTIME_MAX_ELEMENTS)
        return 0;
    for (uint32_t i = 0; i < elements; i++)
        sum += (int64_t)q16_mul(
            qwen_runtime_bf16_to_q16(fixture_le16(a + i * 2u)),
            qwen_runtime_bf16_to_q16(fixture_le16(b + i * 2u)));
    *out = sat_i32(sum);
    return 1;
}

int qwen_runtime_bf16_matvec(const uint8_t *matrix, const uint8_t *vector,
                             uint32_t rows, uint32_t columns, int32_t *out)
{
    if (!matrix || !vector || !out || rows == 0u || columns == 0u ||
        rows > QWEN_RUNTIME_MAX_ELEMENTS || columns > QWEN_RUNTIME_MAX_ELEMENTS ||
        rows > QWEN_RUNTIME_MAX_ELEMENTS / columns)
        return 0;
    for (uint32_t r = 0; r < rows; r++) {
        if (!qwen_runtime_bf16_vector_dot(matrix + r * columns * 2u, vector,
                                          columns, out + r))
            return 0;
    }
    return 1;
}

static uint64_t isqrt_u64(uint64_t n)
{
    uint64_t bit = (uint64_t)1 << 62;
    uint64_t result = 0;
    while (bit > n) bit >>= 2;
    while (bit != 0u) {
        if (n >= result + bit) {
            n -= result + bit;
            result = (result >> 1) + bit;
        } else result >>= 1;
        bit >>= 2;
    }
    return result;
}

int qwen_runtime_bf16_rmsnorm(const uint8_t *input, const uint8_t *weight,
                              uint32_t elements, int32_t epsilon_q16,
                              int32_t *out)
{
    uint64_t sum = 0;
    if (!input || !weight || !out || elements == 0u ||
        elements > QWEN_RUNTIME_MAX_ELEMENTS || epsilon_q16 < 0)
        return 0;
    for (uint32_t i = 0; i < elements; i++) {
        int64_t v = qwen_runtime_bf16_to_q16(fixture_le16(input + i * 2u));
        uint64_t magnitude = v < 0 ? (uint64_t)(-v) : (uint64_t)v;
        uint64_t square = magnitude * magnitude;
        sum = UINT64_MAX - sum < square ? UINT64_MAX : sum + square;
        g_rms_values[i] = sat_i32(v);
    }
    uint64_t mean = sum / elements;
    uint64_t epsilon_q32 = (uint64_t)(uint32_t)epsilon_q16 << 16;
    uint64_t variance_q32 = UINT64_MAX - mean < epsilon_q32 ?
                            UINT64_MAX : mean + epsilon_q32;
    uint64_t scale_q16 = isqrt_u64(variance_q32);
    if (scale_q16 == 0u) return 0;
    for (uint32_t i = 0; i < elements; i++) {
        int64_t normalized = ((int64_t)g_rms_values[i] << 16) /
                             (int64_t)scale_q16;
        out[i] = q16_mul(sat_i32(normalized),
                         qwen_runtime_bf16_to_q16(fixture_le16(weight + i * 2u)));
    }
    return 1;
}

struct q16_copy_context {
    int32_t *dst;
    uint32_t capacity;
};

static int copy_bf16_q16_chunk(uint32_t element_offset, const uint8_t *bytes,
                               uint32_t elements, void *opaque)
{
    struct q16_copy_context *ctx = (struct q16_copy_context *)opaque;
    bf16_q16_table_ensure();
    if (!ctx || !ctx->dst || element_offset > ctx->capacity ||
        elements > ctx->capacity - element_offset)
        return 0;
    for (uint32_t i = 0; i < elements; i++)
        ctx->dst[element_offset + i] = bf16_q16_lookup(
            fixture_le16(bytes + i * 2u));
    return 1;
}

static int stream_q16_vector(const char *name, uint32_t elements,
                             int32_t *dst)
{
    struct q16_copy_context ctx;
    ctx.dst = dst;
    ctx.capacity = elements;
    return qwen_runtime_stream_bf16(name, 0u, elements,
                                    copy_bf16_q16_chunk, &ctx) ==
           QWEN_STREAM_OK;
}

static int q16_matrix_load(const char *name, uint32_t rows, uint32_t columns,
                           int32_t *dst)
{
    const uint8_t *bytes = 0;
    uint64_t count64;
    int result;

    if (!name || !dst || rows == 0u || columns == 0u ||
        columns > QWEN_RUNTIME_FFN_ELEMENTS ||
        (uint64_t)rows > UINT64_MAX / columns)
        return QWEN_STREAM_BAD_ARGUMENT;
    count64 = (uint64_t)rows * columns;
    if (count64 > UINT32_MAX)
        return QWEN_STREAM_LIMIT;

    /* Full-resident prefill can convert a complete tensor in one contiguous
     * pass.  Chunked mode falls back to one bounded row at a time. */
    result = resident_full_slice(name, 0u, (uint32_t)count64, &bytes);
    if (result == QWEN_STREAM_OK) {
        bf16_q16_table_ensure();
        for (uint32_t i = 0u; i < (uint32_t)count64; i++)
            dst[i] = bf16_q16_lookup(fixture_le16(bytes + i * 2u));
        return QWEN_STREAM_OK;
    }
    if (result != QWEN_STREAM_UNSUPPORTED)
        return result;

    for (uint32_t row = 0u; row < rows; row++) {
        struct q16_copy_context ctx;
        ctx.dst = dst + (uint64_t)row * columns;
        ctx.capacity = columns;
        result = stream_bf16_limited(
            name, (uint64_t)row * columns, columns,
            QWEN_RUNTIME_FFN_ELEMENTS, copy_bf16_q16_chunk, &ctx);
        if (result != QWEN_STREAM_OK)
            return result;
    }
    return QWEN_STREAM_OK;
}

static int q16_head_norm(const int32_t *input, const int32_t *weight,
                         uint32_t heads, int32_t *output)
{
    for (uint32_t h = 0; h < heads; h++) {
        uint64_t sum = 0;
        uint32_t base = h * QWEN_RUNTIME_HEAD_DIM;
        for (uint32_t i = 0; i < QWEN_RUNTIME_HEAD_DIM; i++) {
            int64_t value = input[base + i];
            uint64_t magnitude = value < 0 ? (uint64_t)(-value) :
                                             (uint64_t)value;
            uint64_t square = magnitude != 0u &&
                              magnitude > UINT64_MAX / magnitude ? UINT64_MAX :
                              magnitude * magnitude;
            sum = UINT64_MAX - sum < square ? UINT64_MAX : sum + square;
        }
        uint64_t mean = sum / QWEN_RUNTIME_HEAD_DIM;
        uint64_t variance = mean == UINT64_MAX ? UINT64_MAX : mean + 1u;
        uint64_t scale = isqrt_u64(variance);
        if (scale == 0u) return 0;
        for (uint32_t i = 0; i < QWEN_RUNTIME_HEAD_DIM; i++) {
            int64_t normalized = ((int64_t)input[base + i] << 16) /
                                 (int64_t)scale;
            output[base + i] = q16_mul(sat_i32(normalized),
                                       weight[i]);
        }
    }
    return 1;
}

static int32_t q16_exp_neg(int32_t value)
{
    /* Range reduction plus a fifth-order Taylor polynomial on [0, ln(2)].
     * The clamp is the same bounded tail used by the host reference: the
     * omitted mass is below 0.00034 after normalization for a 16-token
     * context. */
    const int32_t ln2 = 45426;
    int32_t x = value < 0 ? 0 : value;
    uint32_t n;
    int32_t remainder, result, term;
    if (x > QWEN_RUNTIME_SOFTMAX_CLAMP_Q16)
        x = QWEN_RUNTIME_SOFTMAX_CLAMP_Q16;
    n = (uint32_t)x / (uint32_t)ln2;
    remainder = x - (int32_t)(n * (uint32_t)ln2);
    result = 65536 - remainder;
    term = q16_mul(remainder, remainder);
    result = sat_i32((int64_t)result + term / 2);
    term = q16_mul(term, remainder);
    result = sat_i32((int64_t)result - term / 6);
    term = q16_mul(term, remainder);
    result = sat_i32((int64_t)result + term / 24);
    term = q16_mul(term, remainder);
    result = sat_i32((int64_t)result - term / 120);
    if (n >= 31u) return 0;
    return result >> n;
}

/* Bounded fixed-point softmax over causal GQA scores. */
static int q16_attention_softmax(uint32_t layer, const int32_t *query,
                         uint32_t query_head, uint32_t kv_head,
                         uint32_t token_count, int32_t *output)
{
    /* These per-head scratch buffers are QWEN_RUNTIME_MAX_CONTEXT_TOKENS wide
     * (256KB + 128KB); as stack locals they overflowed the 256KB user stack the
     * moment attention ran. File-scope static, matching every other large buffer
     * in this runtime (g_kv_cache, g_sequence_hidden, ...). Safe: the service is
     * single-threaded and this function is called sequentially per head, never
     * recursively or re-entrantly. */
    static int64_t scores[QWEN_RUNTIME_MAX_CONTEXT_TOKENS];
    static uint32_t weights[QWEN_RUNTIME_MAX_CONTEXT_TOKENS];
    int64_t peak = INT64_MIN;
    uint64_t total = 0u;
    uint32_t qbase = query_head * QWEN_RUNTIME_HEAD_DIM;
    if (!query || !output || token_count == 0u ||
        layer >= QWEN_RUNTIME_LAYER_COUNT ||
        token_count > QWEN_RUNTIME_KV_CACHE_TOKENS)
        return 0;
    /* 1/sqrt(128) in Q16.16. */
    for (uint32_t token = 0u; token < token_count; token++) {
        int64_t dot = 0;
        uint32_t kbase = kv_head * QWEN_RUNTIME_HEAD_DIM;
        for (uint32_t i = 0u; i < QWEN_RUNTIME_HEAD_DIM; i++)
            dot += q16_mul(query[qbase + i],
                           g_k_cache[layer][token][kbase + i]);
        scores[token] = ((dot * 5793) >> 16);
        if (scores[token] > peak) peak = scores[token];
    }
    for (uint32_t token = 0u; token < token_count; token++) {
        int64_t delta = peak - scores[token];
        if (delta < 0) delta = 0;
        weights[token] = (uint32_t)q16_exp_neg(
            delta > INT32_MAX ? INT32_MAX : (int32_t)delta);
        total += weights[token];
    }
    if (total == 0u) return 0;
    for (uint32_t i = 0u; i < QWEN_RUNTIME_HEAD_DIM; i++) {
        int64_t weighted = 0;
        uint32_t base = kv_head * QWEN_RUNTIME_HEAD_DIM + i;
        for (uint32_t token = 0u; token < token_count; token++)
            weighted += (int64_t)q16_mul(
                (int32_t)weights[token],
                g_kv_cache[layer][token][base]);
        output[qbase + i] = sat_i32((weighted << 16) / (int64_t)total);
    }
    return 1;
}

/* Fixed-point RoPE with the same split-half layout as Qwen3. */
static int32_t q16_sin_small(int32_t angle)
{
    int64_t x = angle;
    int64_t x2 = (x * x) >> 16;
    int64_t x3 = (x2 * x) >> 16;
    int64_t x5 = (x3 * x2) >> 16;
    int64_t x7 = (x5 * x2) >> 16;
    int64_t x9 = (x7 * x2) >> 16;
    return sat_i32(x - x3 / 6 + x5 / 120 - x7 / 5040 + x9 / 362880);
}

static int32_t q16_cos_small(int32_t angle)
{
    int64_t x = angle;
    int64_t x2 = (x * x) >> 16;
    int64_t x4 = (x2 * x2) >> 16;
    int64_t x6 = (x4 * x2) >> 16;
    int64_t x8 = (x6 * x2) >> 16;
    return sat_i32(65536 - x2 / 2 + x4 / 24 - x6 / 720 + x8 / 40320);
}

int qwen_runtime_sincos_q16(int32_t angle, int32_t *sine, int32_t *cosine)
{
    const int64_t pi = 205887;
    const int64_t half_pi = 102944;
    const int64_t two_pi = 411775;
    if (!sine || !cosine) return QWEN_STREAM_BAD_ARGUMENT;

    int64_t reduced = angle;
    while (reduced > pi) reduced -= two_pi;
    while (reduced < -pi) reduced += two_pi;

    int32_t cosine_sign = 1;
    if (reduced > half_pi) {
        reduced = pi - reduced;
        cosine_sign = -1;
    } else if (reduced < -half_pi) {
        reduced = -pi - reduced;
        cosine_sign = -1;
    }

    *sine = q16_sin_small((int32_t)reduced);
    *cosine = cosine_sign * q16_cos_small((int32_t)reduced);
    return QWEN_STREAM_OK;
}

static void qwen_rope(int32_t *values, uint32_t heads, uint32_t position)
{
    const uint32_t half = QWEN_RUNTIME_HEAD_DIM / 2u;
    for (uint32_t head = 0u; head < heads; head++) {
        uint32_t base = head * QWEN_RUNTIME_HEAD_DIM;
        for (uint32_t i = 0u; i < half; i++) {
            int32_t angle = (int32_t)(
                ((uint64_t)position * g_rope_frequency_q32[i] + 32768ull) >>
                16);
            int32_t sine, cosine;
            (void)qwen_runtime_sincos_q16(angle, &sine, &cosine);
            int32_t left = values[base + i];
            int32_t right = values[base + half + i];
            values[base + i] = sat_i32((int64_t)q16_mul(left, cosine) -
                                        q16_mul(right, sine));
            values[base + half + i] =
                sat_i32((int64_t)q16_mul(left, sine) +
                        q16_mul(right, cosine));
        }
    }
}

int qwen_runtime_stream_transformer_gate(const uint8_t *hidden_bf16,
                                         int32_t *out)
{
    if (!hidden_bf16 || !out) return QWEN_STREAM_BAD_ARGUMENT;
    if (!stream_q16_vector("model.layers.0.self_attn.q_norm.weight",
                           QWEN_RUNTIME_HEAD_DIM, g_q_norm_weight) ||
        !stream_q16_vector("model.layers.0.self_attn.k_norm.weight",
                           QWEN_RUNTIME_HEAD_DIM, g_k_norm_weight))
        return QWEN_STREAM_NOT_FOUND;

    for (uint32_t row = 0; row < QWEN_RUNTIME_Q_ELEMENTS; row++)
        if (qwen_runtime_stream_projection_dot(
                "model.layers.0.self_attn.q_proj.weight", row,
                QWEN_RUNTIME_HIDDEN_ELEMENTS, hidden_bf16,
                &g_transformer_q[row]) != QWEN_STREAM_OK)
            return QWEN_STREAM_IO;
    for (uint32_t row = 0; row < QWEN_RUNTIME_KV_ELEMENTS; row++) {
        if (qwen_runtime_stream_projection_dot(
                "model.layers.0.self_attn.k_proj.weight", row,
                QWEN_RUNTIME_HIDDEN_ELEMENTS, hidden_bf16,
                &g_transformer_k[row]) != QWEN_STREAM_OK ||
            qwen_runtime_stream_projection_dot(
                "model.layers.0.self_attn.v_proj.weight", row,
                QWEN_RUNTIME_HIDDEN_ELEMENTS, hidden_bf16,
                &g_transformer_v[row]) != QWEN_STREAM_OK)
            return QWEN_STREAM_IO;
    }
    if (!q16_head_norm(g_transformer_q, g_q_norm_weight,
                       QWEN_RUNTIME_Q_HEADS, g_transformer_q_norm) ||
        !q16_head_norm(g_transformer_k, g_k_norm_weight,
                       QWEN_RUNTIME_KV_HEADS, g_transformer_k_norm))
        return QWEN_STREAM_LIMIT;
    qwen_rope(g_transformer_q_norm, QWEN_RUNTIME_Q_HEADS, 0u);
    qwen_rope(g_transformer_k_norm, QWEN_RUNTIME_KV_HEADS, 0u);

    /* Self-test operates on a single token at layer 0, position 0. */
    for (uint32_t i = 0; i < QWEN_RUNTIME_KV_ELEMENTS; i++)
        g_k_cache[0][0][i] = g_transformer_k_norm[i];
    for (uint32_t i = 0; i < QWEN_RUNTIME_KV_ELEMENTS; i++)
        g_kv_cache[0][0][i] = g_transformer_v[i];

    for (uint32_t qh = 0; qh < QWEN_RUNTIME_Q_HEADS; qh++) {
        uint32_t kvh = qh / (QWEN_RUNTIME_Q_HEADS / QWEN_RUNTIME_KV_HEADS);
        if (!q16_attention_softmax(0u, g_transformer_q_norm, qh, kvh,
                           1u, g_transformer_output))
            return QWEN_STREAM_LIMIT;
    }
    for (uint32_t i = 0; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++) {
        int32_t hidden = qwen_runtime_bf16_to_q16(
            fixture_le16(hidden_bf16 + i * 2u));
        int32_t projected;
        int result = stream_q16_projection(
            "model.layers.0.self_attn.o_proj.weight", i,
            QWEN_RUNTIME_Q_ELEMENTS, g_transformer_output, &projected);
        if (result != QWEN_STREAM_OK) return result;
        out[i] = sat_i32((int64_t)projected + hidden);
    }
    return QWEN_STREAM_OK;
}

void qwen_runtime_stream_reset(void)
{
    g_cache_len = 0u;
}

struct q16_dot_context {
    const int32_t *vector;
    uint32_t capacity;
    int64_t sum;
};

static int q16_dot_chunk(uint32_t element_offset, const uint8_t *bytes,
                         uint32_t elements, void *opaque)
{
    struct q16_dot_context *ctx = (struct q16_dot_context *)opaque;
    int64_t sums[4] = {0, 0, 0, 0};
    bf16_q16_table_ensure();
    if (!ctx || !ctx->vector || element_offset > ctx->capacity ||
        elements > ctx->capacity - element_offset) {
        print("[qwen] dot callback bounds offset=");
        print_u64(element_offset);
        print(" elements=");
        print_u64(elements);
        print(" capacity=");
        print_u64(ctx ? ctx->capacity : 0u);
        print("\n");
        return 0;
    }
    uint32_t i = 0u;
    for (; i + 3u < elements; i += 4u) {
        sums[0] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + i * 2u)),
            ctx->vector[element_offset + i]);
        sums[1] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + (i + 1u) * 2u)),
            ctx->vector[element_offset + i + 1u]);
        sums[2] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + (i + 2u) * 2u)),
            ctx->vector[element_offset + i + 2u]);
        sums[3] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + (i + 3u) * 2u)),
            ctx->vector[element_offset + i + 3u]);
    }
    for (; i < elements; i++)
        sums[0] += q16_mul(
            bf16_q16_lookup(fixture_le16(bytes + i * 2u)),
            ctx->vector[element_offset + i]);
    ctx->sum += sums[0] + sums[1] + sums[2] + sums[3];
    return 1;
}

static int q16_rmsnorm_stream(const int32_t *input, int32_t *out)
{
    uint64_t squares = 0u;
    if (!input || !out ||
        !stream_q16_vector("model.norm.weight",
                           QWEN_RUNTIME_HIDDEN_ELEMENTS, g_final_norm_weight))
        return 0;
    for (uint32_t i = 0; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++) {
        uint64_t magnitude = input[i] < 0 ? (uint64_t)(-input[i]) :
                                           (uint64_t)input[i];
        uint64_t square = magnitude != 0u &&
                          magnitude > UINT64_MAX / magnitude ?
                          UINT64_MAX : magnitude * magnitude;
        squares = UINT64_MAX - square < squares ? UINT64_MAX : squares + square;
    }
    uint64_t mean = squares / QWEN_RUNTIME_HIDDEN_ELEMENTS;
    uint64_t variance = mean == UINT64_MAX ? UINT64_MAX : mean + 1u;
    uint64_t scale = isqrt_u64(variance);
    if (scale == 0u) return 0;
    for (uint32_t i = 0; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
        out[i] = q16_mul(sat_i32(((int64_t)input[i] << 16) /
                                  (int64_t)scale), g_final_norm_weight[i]);
    return 1;
}

int qwen_runtime_stream_greedy_token(const uint8_t *hidden_bf16,
                                     uint32_t vocab_rows, uint32_t eos_token,
                                     uint32_t *token_id)
{
    int64_t best = INT64_MIN;
    uint32_t selected = 0u;
    if (!hidden_bf16 || !token_id || vocab_rows == 0u ||
        vocab_rows > QWEN_RUNTIME_MAX_VOCAB_ROWS)
        return QWEN_STREAM_BAD_ARGUMENT;
    if (qwen_runtime_stream_transformer_gate(hidden_bf16,
                                             g_transformer_output) != QWEN_STREAM_OK)
        return QWEN_STREAM_IO;
    if (!q16_rmsnorm_stream(g_transformer_output, g_final_norm))
        return QWEN_STREAM_NOT_FOUND;
    for (uint32_t row = 0; row < vocab_rows; row++) {
        struct q16_dot_context ctx;
        int result;
        ctx.vector = g_final_norm;
        ctx.capacity = QWEN_RUNTIME_HIDDEN_ELEMENTS;
        ctx.sum = 0;
        result = stream_bf16_limited("model.embed_tokens.weight",
                                     (uint64_t)row * QWEN_RUNTIME_HIDDEN_ELEMENTS,
                                     QWEN_RUNTIME_HIDDEN_ELEMENTS,
                                     QWEN_RUNTIME_HIDDEN_ELEMENTS,
                                     q16_dot_chunk, &ctx);
        if (result != QWEN_STREAM_OK) return result;
        if (row == 0u || ctx.sum > best) {
            best = ctx.sum;
            selected = row;
        }
    }
    *token_id = selected;
    return selected == eos_token ? QWEN_STREAM_EOS : QWEN_STREAM_OK;
}

int qwen_runtime_stream_generate(const uint8_t *hidden_bf16,
                                 uint32_t token_count, uint32_t vocab_rows,
                                 uint32_t eos_token, qwen_runtime_token_fn fn,
                                 void *context)
{
    if (!hidden_bf16 || !fn || token_count == 0u ||
        token_count > QWEN_RUNTIME_MAX_GENERATED_TOKENS)
        return QWEN_STREAM_BAD_ARGUMENT;
    qwen_runtime_stream_reset();
    for (uint32_t i = 0; i < token_count; i++) {
        uint32_t token;
        int result = qwen_runtime_stream_greedy_token(
            hidden_bf16 + (uint64_t)i * QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u,
            vocab_rows, eos_token, &token);
        if (result == QWEN_STREAM_EOS) return QWEN_STREAM_EOS;
        if (result != QWEN_STREAM_OK || !fn(token, context))
            return result == QWEN_STREAM_OK ? QWEN_STREAM_IO : result;
        print("[qwen] GENERATED TOKEN ");
        print_u64(token);
        print("\n");
    }
    return QWEN_STREAM_OK;
}

int qwen_runtime_set_token_ids(const uint32_t *token_ids, uint32_t count,
                               uint32_t vocab_rows)
{
    if (!token_ids || count == 0u || count > QWEN_RUNTIME_MAX_TOKEN_IDS ||
        vocab_rows == 0u || vocab_rows > QWEN_RUNTIME_MAX_VOCAB_ROWS)
        return QWEN_STREAM_BAD_ARGUMENT;
    for (uint32_t i = 0; i < count; i++) {
        if (token_ids[i] >= vocab_rows) return QWEN_STREAM_BAD_ARGUMENT;
        g_input_token_ids[i] = token_ids[i];
    }
    g_input_token_count = count;
    return QWEN_STREAM_OK;
}

int qwen_runtime_decode_bpe_ids(const uint8_t *serialized, uint32_t bytes,
                                uint32_t vocab_rows, uint32_t *token_ids,
                                uint32_t capacity, uint32_t *count)
{
    static const uint8_t magic[8] = {'Q','B','P','E','1',0,0,0};
    uint32_t n;
    if (!serialized || !token_ids || !count || bytes < 8u ||
        bytes > QWEN_RUNTIME_BPE_MAX_BYTES ||
        vocab_rows == 0u || vocab_rows > QWEN_RUNTIME_MAX_VOCAB_ROWS ||
        capacity == 0u || capacity > QWEN_RUNTIME_MAX_TOKEN_IDS)
        return QWEN_STREAM_BAD_ARGUMENT;
    for (uint32_t i = 0; i < 8u; i++)
        if (serialized[i] != magic[i]) return QWEN_STREAM_MALFORMED;
    if ((bytes - 8u) == 0u || ((bytes - 8u) & 3u) != 0u)
        return QWEN_STREAM_MALFORMED;
    n = (bytes - 8u) / 4u;
    if (n > capacity || n > QWEN_RUNTIME_MAX_TOKEN_IDS)
        return QWEN_STREAM_LIMIT;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t at = 8u + i * 4u;
        uint32_t id = (uint32_t)serialized[at] |
                      ((uint32_t)serialized[at + 1u] << 8) |
                      ((uint32_t)serialized[at + 2u] << 16) |
                      ((uint32_t)serialized[at + 3u] << 24);
        if (id >= vocab_rows) return QWEN_STREAM_BAD_ARGUMENT;
        token_ids[i] = id;
    }
    *count = n;
    return qwen_runtime_set_token_ids(token_ids, n, vocab_rows);
}

static uint16_t qwen_byte_symbol(uint8_t value)
{
    /* GPT-2/Qwen's reversible byte alphabet.  Values not printable in the
     * preferred alphabet occupy the contiguous extension 256..511. */
    int preferred = (value >= 33u && value <= 126u) ||
                    (value >= 161u && value <= 172u) ||
                    (value >= 174u);  /* uint8_t: upper bound 255 is implicit */
    if (preferred) return value;
    uint16_t extension = 0u;
    for (uint32_t candidate = 0u; candidate < value; candidate++) {
        if (!((candidate >= 33u && candidate <= 126u) ||
              (candidate >= 161u && candidate <= 172u) ||
              (candidate >= 174u && candidate <= 255u)))
            extension++;
    }
    return (uint16_t)(256u + extension);
}

static int qwen_utf8_valid(const uint8_t *text, uint32_t bytes)
{
    for (uint32_t i = 0u; i < bytes; i++) {
        uint8_t c = text[i];
        uint32_t need = c < 0x80u ? 0u :
                        c < 0xe0u ? 1u : c < 0xf0u ? 2u :
                        c < 0xf8u ? 3u : 99u;
        if (need == 99u || i + need >= bytes) return 0;
        if (need == 1u && c < 0xc2u) return 0;
        if (need == 2u && (c < 0xe0u || c > 0xefu)) return 0;
        if (need == 3u && (c < 0xf0u || c > 0xf4u)) return 0;
        for (uint32_t j = 1u; j <= need; j++)
            if ((text[i + j] & 0xc0u) != 0x80u) return 0;
        if (need == 2u && c == 0xe0u && text[i + 1u] < 0xa0u) return 0;
        if (need == 2u && c == 0xedu && text[i + 1u] >= 0xa0u) return 0;
        if (need == 3u && c == 0xf0u && text[i + 1u] < 0x90u) return 0;
        if (need == 3u && c == 0xf4u && text[i + 1u] >= 0x90u) return 0;
        i += need;
    }
    return 1;
}

static int qwen_bpe_piece_equal(const uint16_t *symbols, uint16_t start,
                                uint16_t length, const uint16_t *wanted,
                                uint16_t wanted_length)
{
    if (!wanted || length != wanted_length) return 0;
    for (uint32_t i = 0u; i < length; i++)
        if (symbols[start + i] != wanted[i]) return 0;
    return 1;
}

static int qwen_tokenizer_tables_valid(
    const struct qwen_runtime_tokenizer *tokenizer)
{
    if (!tokenizer || !tokenizer->vocab || !tokenizer->merges ||
        tokenizer->vocab_count == 0u ||
        tokenizer->vocab_count > QWEN_RUNTIME_MAX_BPE_VOCAB_ENTRIES ||
        tokenizer->merge_count > QWEN_RUNTIME_MAX_BPE_MERGES ||
        tokenizer->added_count > QWEN_RUNTIME_MAX_BPE_SYMBOLS ||
        (tokenizer->added_count != 0u && !tokenizer->added_tokens))
        return 0;
    for (uint32_t i = 0u; i < tokenizer->vocab_count; i++) {
        const struct qwen_runtime_token_entry *entry = &tokenizer->vocab[i];
        if (!entry->symbols || entry->length == 0u ||
            entry->length > QWEN_RUNTIME_MAX_BPE_SYMBOLS ||
            entry->token_id >= QWEN_RUNTIME_MAX_VOCAB_ROWS)
            return 0;
    }
    for (uint32_t i = 0u; i < tokenizer->added_count; i++) {
        const struct qwen_runtime_token_entry *entry =
            &tokenizer->added_tokens[i];
        if (!entry->symbols || entry->length == 0u ||
            entry->length > QWEN_RUNTIME_MAX_BPE_SYMBOLS ||
            entry->token_id >= QWEN_RUNTIME_MAX_VOCAB_ROWS)
            return 0;
    }
    for (uint32_t i = 0u; i < tokenizer->merge_count; i++) {
        const struct qwen_runtime_merge *merge = &tokenizer->merges[i];
        if ((merge->left_symbols && merge->left_length == 0u) ||
            (merge->right_symbols && merge->right_length == 0u) ||
            (!merge->left_symbols && merge->left > 511u) ||
            (!merge->right_symbols && merge->right > 511u) ||
            merge->left_length > QWEN_RUNTIME_MAX_BPE_SYMBOLS ||
            merge->right_length > QWEN_RUNTIME_MAX_BPE_SYMBOLS)
            return 0;
    }
    return 1;
}

/*
 * Load a host-generated SUTOK1 table (scripts/build_tokenizer_tables.py) into a
 * qwen_runtime_tokenizer.  The guest does not parse tokenizer.json; it maps this
 * flat, bounds-checked blob to static storage with pointer fixups only.  All
 * offsets/lengths are validated against the pool before any symbol pointer is
 * formed, so a malformed table is rejected here rather than faulting later.
 */
#define QWEN_TOK_POOL_MAX     1200000u   /* uint16 symbols (real table ~825k) */
#define QWEN_TOK_ADDED_MAX    1024u
static uint16_t g_tok_pool[QWEN_TOK_POOL_MAX];
static struct qwen_runtime_token_entry g_tok_vocab[QWEN_RUNTIME_MAX_BPE_VOCAB_ENTRIES];
static struct qwen_runtime_token_entry g_tok_added[QWEN_TOK_ADDED_MAX];
static struct qwen_runtime_merge g_tok_merges[QWEN_RUNTIME_MAX_BPE_MERGES];

int qwen_runtime_load_tokenizer(const uint8_t *blob, uint32_t len,
                                struct qwen_runtime_tokenizer *out)
{
    static const uint8_t magic[8] = {'S','U','T','O','K','1',0,0};
    if (!blob || !out || len < 32u) return QWEN_STREAM_MALFORMED;
    for (uint32_t i = 0u; i < 8u; i++)
        if (blob[i] != magic[i]) return QWEN_STREAM_MALFORMED;
    if (le32(blob + 8u) != 1u) return QWEN_STREAM_MALFORMED;
    uint32_t flags = le32(blob + 12u);
    uint32_t vocab_count = le32(blob + 16u);
    uint32_t merge_count = le32(blob + 20u);
    uint32_t added_count = le32(blob + 24u);
    uint32_t pool_len = le32(blob + 28u);
    if (vocab_count == 0u || vocab_count > QWEN_RUNTIME_MAX_BPE_VOCAB_ENTRIES ||
        merge_count > QWEN_RUNTIME_MAX_BPE_MERGES ||
        added_count > QWEN_TOK_ADDED_MAX || pool_len > QWEN_TOK_POOL_MAX)
        return QWEN_STREAM_MALFORMED;

    uint64_t need = 32ull + (uint64_t)pool_len * 2ull +
                    (uint64_t)vocab_count * 10ull + (uint64_t)added_count * 10ull +
                    (uint64_t)merge_count * 16ull;
    if ((uint64_t)len < need) return QWEN_STREAM_MALFORMED;

    const uint8_t *p = blob + 32u;
    for (uint32_t i = 0u; i < pool_len; i++) {
        uint16_t s = le16(p + i * 2u);
        if (s > 511u) return QWEN_STREAM_MALFORMED;
        g_tok_pool[i] = s;
    }
    p += (uint64_t)pool_len * 2ull;

    for (uint32_t i = 0u; i < vocab_count; i++) {
        uint32_t id = le32(p); uint32_t off = le32(p + 4u);
        uint16_t sl = le16(p + 8u);
        if (sl == 0u || (uint64_t)off + sl > pool_len ||
            id >= QWEN_RUNTIME_MAX_VOCAB_ROWS ||
            sl > QWEN_RUNTIME_MAX_BPE_SYMBOLS)
            return QWEN_STREAM_MALFORMED;
        g_tok_vocab[i].symbols = &g_tok_pool[off];
        g_tok_vocab[i].length = sl;
        g_tok_vocab[i].token_id = id;
        p += 10u;
    }
    for (uint32_t i = 0u; i < added_count; i++) {
        uint32_t id = le32(p); uint32_t off = le32(p + 4u);
        uint16_t sl = le16(p + 8u);
        if (sl == 0u || (uint64_t)off + sl > pool_len ||
            id >= QWEN_RUNTIME_MAX_VOCAB_ROWS ||
            sl > QWEN_RUNTIME_MAX_BPE_SYMBOLS)
            return QWEN_STREAM_MALFORMED;
        g_tok_added[i].symbols = &g_tok_pool[off];
        g_tok_added[i].length = sl;
        g_tok_added[i].token_id = id;
        p += 10u;
    }
    for (uint32_t i = 0u; i < merge_count; i++) {
        uint32_t rank = le32(p);
        uint32_t loff = le32(p + 4u); uint16_t ll = le16(p + 8u);
        uint32_t roff = le32(p + 10u); uint16_t rl = le16(p + 14u);
        if (ll == 0u || rl == 0u ||
            (uint64_t)loff + ll > pool_len || (uint64_t)roff + rl > pool_len ||
            ll > QWEN_RUNTIME_MAX_BPE_SYMBOLS || rl > QWEN_RUNTIME_MAX_BPE_SYMBOLS)
            return QWEN_STREAM_MALFORMED;
        g_tok_merges[i].left = 0u;
        g_tok_merges[i].right = 0u;
        g_tok_merges[i].rank = rank;
        g_tok_merges[i].left_symbols = &g_tok_pool[loff];
        g_tok_merges[i].left_length = ll;
        g_tok_merges[i].right_symbols = &g_tok_pool[roff];
        g_tok_merges[i].right_length = rl;
        p += 16u;
    }

    out->vocab = g_tok_vocab;
    out->vocab_count = vocab_count;
    out->merges = g_tok_merges;
    out->merge_count = merge_count;
    out->added_tokens = added_count ? g_tok_added : 0;
    out->added_count = added_count;
    out->flags = flags;
    if (!qwen_tokenizer_tables_valid(out)) return QWEN_STREAM_MALFORMED;
    return QWEN_STREAM_OK;
}

static uint32_t qwen_added_token_at(
    const uint8_t *utf8, uint32_t bytes, uint32_t offset,
    const struct qwen_runtime_tokenizer *tokenizer, uint32_t *match_length)
{
    uint32_t selected = UINT32_MAX;
    uint32_t selected_length = 0u;
    if (!utf8 || !tokenizer || !match_length || offset >= bytes)
        return UINT32_MAX;
    for (uint32_t a = 0u; a < tokenizer->added_count; a++) {
        const struct qwen_runtime_token_entry *entry =
            &tokenizer->added_tokens[a];
        if (!entry->symbols || entry->length == 0u ||
            entry->length <= selected_length ||
            entry->length > bytes - offset)
            continue;
        uint32_t match = 1u;
        for (uint32_t j = 0u; j < entry->length; j++) {
            if (qwen_byte_symbol(utf8[offset + j]) != entry->symbols[j]) {
                match = 0u;
                break;
            }
        }
        if (match) {
            selected = a;
            selected_length = entry->length;
        }
    }
    *match_length = selected_length;
    return selected;
}

int qwen_runtime_tokenize_utf8(const uint8_t *utf8, uint32_t bytes,
                               const struct qwen_runtime_tokenizer *tokenizer,
                               uint32_t *token_ids, uint32_t capacity,
                               uint32_t *count)
{
    uint32_t pieces;
    if (!utf8 || !tokenizer || !token_ids || !count || bytes == 0u ||
        bytes > QWEN_RUNTIME_BPE_MAX_BYTES || capacity == 0u ||
        capacity > QWEN_RUNTIME_MAX_TOKEN_IDS)
        return QWEN_STREAM_BAD_ARGUMENT;
    if ((tokenizer->flags & QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS) !=
            QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS) {
        int unsupported = QWEN_STREAM_UNSUPPORTED;
        return unsupported;
    }
    if (!qwen_tokenizer_tables_valid(tokenizer))
        return QWEN_STREAM_MALFORMED;
    if (!qwen_utf8_valid(utf8, bytes)) return QWEN_STREAM_MALFORMED;
    if (bytes > QWEN_RUNTIME_MAX_BPE_SYMBOLS)
        return QWEN_STREAM_LIMIT;
    pieces = 0u;
    for (uint32_t i = 0u; i < bytes;) {
        uint32_t selected_length = 0u;
        uint32_t selected = qwen_added_token_at(
            utf8, bytes, i, tokenizer, &selected_length);
        if (selected != UINT32_MAX) {
            g_bpe_symbols[pieces] = 0x8000u;
            g_bpe_added[pieces] = (uint16_t)selected;
            g_bpe_start[pieces] = (uint16_t)pieces;
            g_bpe_length[pieces++] = 1u;
            i += selected_length;
        } else {
            g_bpe_symbols[pieces] = qwen_byte_symbol(utf8[i++]);
            g_bpe_added[pieces] = UINT16_MAX;
            g_bpe_start[pieces] = (uint16_t)pieces;
            g_bpe_length[pieces++] = 1u;
        }
    }
    /* Merge the lowest-ranked pair until no pair is present.  Every table
     * lookup is bounded; generated Qwen tables therefore cannot cause an
     * unbounded guest loop or an allocation. */
    for (;;) {
        uint32_t best = UINT32_MAX, best_rank = UINT32_MAX;
        for (uint32_t i = 0u; i + 1u < pieces; i++) {
            for (uint32_t m = 0u; m < tokenizer->merge_count; m++) {
                const struct qwen_runtime_merge *merge = &tokenizer->merges[m];
                const uint16_t *left = merge->left_symbols;
                const uint16_t *right = merge->right_symbols;
                uint16_t left_length = merge->left_length;
                uint16_t right_length = merge->right_length;
                if (!left) {
                    left = &merge->left;
                    left_length = 1u;
                }
                if (!right) {
                    right = &merge->right;
                    right_length = 1u;
                }
                if (merge->rank >= best_rank) continue;
                if (g_bpe_added[i] != UINT16_MAX ||
                    g_bpe_added[i + 1u] != UINT16_MAX)
                    continue;
                if (qwen_bpe_piece_equal(g_bpe_symbols, g_bpe_start[i],
                                         g_bpe_length[i], left,
                                         left_length) &&
                    qwen_bpe_piece_equal(g_bpe_symbols,
                                         g_bpe_start[i + 1u],
                                         g_bpe_length[i + 1u], right,
                                         right_length)) {
                    best = i;
                    best_rank = merge->rank;
                }
            }
        }
        if (best == UINT32_MAX) break;
        uint32_t merged_length = (uint32_t)g_bpe_length[best] +
                                 g_bpe_length[best + 1u];
        if (merged_length > UINT16_MAX) return QWEN_STREAM_LIMIT;
        g_bpe_length[best] = (uint16_t)merged_length;
        g_bpe_added[best] = UINT16_MAX;
        for (uint32_t i = best + 1u; i + 1u < pieces; i++) {
            g_bpe_start[i] = g_bpe_start[i + 1u];
            g_bpe_length[i] = g_bpe_length[i + 1u];
            g_bpe_added[i] = g_bpe_added[i + 1u];
        }
        pieces--;
    }
    if (pieces > capacity) return QWEN_STREAM_LIMIT;
    for (uint32_t p = 0u; p < pieces; p++) {
        uint32_t found = UINT32_MAX;
        if (g_bpe_added[p] != UINT16_MAX) {
            found = tokenizer->added_tokens[g_bpe_added[p]].token_id;
        }
        for (uint32_t v = 0u; found == UINT32_MAX &&
                            v < tokenizer->vocab_count; v++) {
            const struct qwen_runtime_token_entry *entry =
                &tokenizer->vocab[v];
            if (entry->token_id >= QWEN_RUNTIME_MAX_VOCAB_ROWS) continue;
            if (qwen_bpe_piece_equal(g_bpe_symbols, g_bpe_start[p],
                                     g_bpe_length[p], entry->symbols,
                                     entry->length)) {
                found = entry->token_id;
                break;
            }
        }
        if (found == UINT32_MAX) {
            int unsupported = QWEN_STREAM_UNSUPPORTED;
            return unsupported;
        }
        token_ids[p] = found;
    }
    *count = pieces;
    return qwen_runtime_set_token_ids(token_ids, pieces,
                                       QWEN_RUNTIME_MAX_VOCAB_ROWS);
}

/* ---- pre-tokenizer + full text encode/decode -------------------------------
 * qwen_runtime_tokenize_utf8 tokenizes ONE pre-tokenized segment. Real text
 * must first be split by the Qwen/GPT-2 pre-tokenizer regex, then byte-BPE'd
 * per piece. This front-end implements that split for ASCII (letters/digits/
 * whitespace/punctuation), which is bit-exact for English and code. A byte
 * >= 0x80 needs the Unicode \p{L}/\p{N} tables (a later stage) and is refused
 * HONESTLY here rather than mis-split — never a wrong-token guess. */
static int qai_letter(uint8_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static int qai_digit(uint8_t c)  { return c >= '0' && c <= '9'; }
static int qai_space(uint8_t c)  { return c == ' ' || c == '\t' || c == '\n' ||
                                          c == '\r' || c == '\f' || c == '\v'; }
static int qai_crlf(uint8_t c)   { return c == '\r' || c == '\n'; }

/* Match a contraction ('s 't 're 've 'm 'll 'd, case-insensitive) at t[i].
 * Returns its length (1 = the apostrophe itself never matches alone) or 0. */
static uint32_t qai_contraction(const uint8_t *t, uint32_t n, uint32_t i)
{
    if (i >= n || t[i] != '\'') return 0u;
    uint8_t a = (i + 1u < n) ? (uint8_t)(t[i + 1u] | 0x20u) : 0u;
    uint8_t b = (i + 2u < n) ? (uint8_t)(t[i + 2u] | 0x20u) : 0u;
    if (a == 's' || a == 't' || a == 'm' || a == 'd') return 2u;
    if ((a == 'r' && b == 'e') || (a == 'v' && b == 'e') ||
        (a == 'l' && b == 'l')) return 3u;
    return 0u;
}

/* One pre-tokenizer step at t[i]; returns the piece length (>=1), or 0 if a
 * non-ASCII byte blocks the ASCII front-end. */
static uint32_t qai_pretoken_step(const uint8_t *t, uint32_t n, uint32_t i)
{
    uint8_t c = t[i];
    if (c >= 0x80u) return 0u;                    /* Unicode: not this stage */
    uint32_t j;
    /* 1. contractions */
    uint32_t k = qai_contraction(t, n, i);
    if (k) return k;
    /* 2. [^\r\n\p{L}\p{N}]? \p{L}+ */
    j = i;
    if (!qai_crlf(c) && !qai_letter(c) && !qai_digit(c)) j++; /* optional prefix */
    if (j < n && (t[j] & 0x80u) == 0u && qai_letter(t[j])) {
        while (j < n && (t[j] & 0x80u) == 0u && qai_letter(t[j])) j++;
        return j - i;
    }
    /* 3. \p{N} (single digit) */
    if (qai_digit(c)) return 1u;
    /* 4.  ?[^\s\p{L}\p{N}]+[\r\n]* */
    j = i;
    if (c == ' ') j++;                            /* optional single space */
    if (j < n && (t[j] & 0x80u) == 0u && !qai_space(t[j]) &&
        !qai_letter(t[j]) && !qai_digit(t[j])) {
        while (j < n && (t[j] & 0x80u) == 0u && !qai_space(t[j]) &&
               !qai_letter(t[j]) && !qai_digit(t[j])) j++;
        while (j < n && qai_crlf(t[j])) j++;
        return j - i;
    }
    /* 5. \s*[\r\n]+  and  6/7. \s+ (trailing-aware) */
    if (qai_space(c)) {
        j = i;
        while (j < n && qai_space(t[j])) j++;
        /* \s*[\r\n]+: if the run ends in CR/LF keep it whole; else this is a
         * plain whitespace run. Either way the greedy run is the piece, except
         * \s+(?!\S): a run followed by a non-space keeps its last space for the
         * next word. Match HF: if the run is followed by a non-space char, drop
         * the final space so it prefixes the following token (branch 2). */
        int ends_crlf = (j > i) && qai_crlf(t[j - 1u]);
        if (!ends_crlf && j < n && !qai_space(t[j]) && (j - i) >= 1u)
            j--;                                  /* leave one space for the word */
        if (j == i) j = i + 1u;                   /* never zero-length */
        return j - i;
    }
    return 1u;                                    /* lone byte (shouldn't hit) */
}

int qwen_runtime_encode_text(const uint8_t *utf8, uint32_t bytes,
                             const struct qwen_runtime_tokenizer *tokenizer,
                             uint32_t *token_ids, uint32_t capacity,
                             uint32_t *count)
{
    if (!utf8 || !tokenizer || !token_ids || !count || capacity == 0u ||
        bytes == 0u || bytes > QWEN_RUNTIME_BPE_MAX_BYTES)
        return QWEN_STREAM_BAD_ARGUMENT;
    if ((tokenizer->flags & QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS) !=
            QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS)
        return QWEN_STREAM_UNSUPPORTED;
    if (!qwen_utf8_valid(utf8, bytes)) return QWEN_STREAM_MALFORMED;

    uint32_t total = 0u;
    uint32_t i = 0u;
    /* Per-piece scratch. static, not a 32KB stack array: the user stack is
     * bounded and single-threaded, sequential use is safe (same pattern as the
     * runtime's other large buffers). */
    static uint32_t pids[QWEN_RUNTIME_MAX_BPE_SYMBOLS];
    while (i < bytes) {
        uint32_t special_length = 0u;
        uint32_t special = qwen_added_token_at(
            utf8, bytes, i, tokenizer, &special_length);
        if (special != UINT32_MAX) {
            if (total >= capacity) return QWEN_STREAM_LIMIT;
            token_ids[total++] = tokenizer->added_tokens[special].token_id;
            i += special_length;
            continue;
        }
        uint32_t segment_end = bytes;
        for (uint32_t scan = i + 1u; scan < bytes; scan++) {
            uint32_t ignored_length = 0u;
            if (qwen_added_token_at(utf8, bytes, scan, tokenizer,
                                    &ignored_length) != UINT32_MAX) {
                segment_end = scan;
                break;
            }
        }
        uint32_t plen = qai_pretoken_step(utf8, segment_end, i);
        if (plen == 0u) return QWEN_STREAM_UNSUPPORTED;   /* non-ASCII byte */
        uint32_t pn = 0u;
        int rc = qwen_runtime_tokenize_utf8(utf8 + i, plen, tokenizer,
                                            pids, QWEN_RUNTIME_MAX_BPE_SYMBOLS,
                                            &pn);
        if (rc != QWEN_STREAM_OK) return rc;
        if (total + pn > capacity) return QWEN_STREAM_LIMIT;
        for (uint32_t k = 0u; k < pn; k++) token_ids[total++] = pids[k];
        i += plen;
    }
    if (total == 0u) return QWEN_STREAM_MALFORMED;
    *count = total;
    /* Load the full prompt as THE runtime input (tokenize_utf8 set only the
     * last piece). */
    return qwen_runtime_set_token_ids(token_ids, total,
                                      QWEN_RUNTIME_MAX_VOCAB_ROWS);
}

/* symbol (GPT-2 codepoint 33..511) -> original byte, inverse of qwen_byte_symbol. */
static int qai_symbol_to_byte(uint16_t symbol, uint8_t *out)
{
    for (uint32_t b = 0u; b < 256u; b++)
        if (qwen_byte_symbol((uint8_t)b) == symbol) { *out = (uint8_t)b; return 1; }
    return 0;
}

int qwen_runtime_decode_tokens(const struct qwen_runtime_tokenizer *tokenizer,
                               const uint32_t *token_ids, uint32_t count,
                               uint8_t *out, uint32_t capacity, uint32_t *out_len)
{
    if (!tokenizer || !token_ids || !out || !out_len || capacity == 0u)
        return QWEN_STREAM_BAD_ARGUMENT;
    uint32_t at = 0u;
    for (uint32_t t = 0u; t < count; t++) {
        uint32_t id = token_ids[t];
        const struct qwen_runtime_token_entry *entry = 0;
        /* Base vocab is dense and id-sorted, so vocab[id] is the O(1) hit; fall
         * back to a scan of added/special tokens (high, sparse ids). */
        if (id < tokenizer->vocab_count &&
            tokenizer->vocab[id].token_id == id)
            entry = &tokenizer->vocab[id];
        for (uint32_t a = 0u; !entry && a < tokenizer->added_count; a++)
            if (tokenizer->added_tokens[a].token_id == id)
                entry = &tokenizer->added_tokens[a];
        for (uint32_t v = 0u; !entry && v < tokenizer->vocab_count; v++)
            if (tokenizer->vocab[v].token_id == id)
                entry = &tokenizer->vocab[v];
        if (!entry) return QWEN_STREAM_NOT_FOUND;
        for (uint32_t s = 0u; s < entry->length; s++) {
            uint8_t byte;
            if (!qai_symbol_to_byte(entry->symbols[s], &byte))
                return QWEN_STREAM_MALFORMED;
            if (at >= capacity) return QWEN_STREAM_LIMIT;
            out[at++] = byte;
        }
    }
    *out_len = at;
    return QWEN_STREAM_OK;
}

int qwen_runtime_sample_logits(const int32_t *logits, uint32_t vocab_rows,
                               uint32_t top_k, int32_t temperature_q16,
                               uint32_t *state, uint32_t *token_id)
{
    /* A bounded integer top-k sampler. The fixed-point exp(-x) approximation
     * avoids floating point; one weighted draw selects among the candidates. */
    static uint32_t candidates[256];
    static uint32_t weights[256];
    uint32_t n = 0u, total = 0u, random_value;
    if (!logits || !state || !token_id || vocab_rows == 0u ||
        vocab_rows > QWEN_RUNTIME_MAX_VOCAB_ROWS || top_k == 0u ||
        top_k > 256u || temperature_q16 <= 0)
        return QWEN_STREAM_BAD_ARGUMENT;
    for (uint32_t row = 0; row < vocab_rows; row++) {
        uint32_t at = n;
        while (at != 0u && logits[candidates[at - 1u]] < logits[row]) at--;
        if (n < top_k) {
            for (uint32_t j = n; j > at; j--) candidates[j] = candidates[j - 1u];
            candidates[at] = row;
            n++;
        } else if (at < top_k) {
            for (uint32_t j = top_k - 1u; j > at; j--) candidates[j] = candidates[j - 1u];
            candidates[at] = row;
        }
    }
    int32_t best = logits[candidates[0]];
    for (uint32_t i = 0; i < n; i++) {
        int64_t delta = (int64_t)best - logits[candidates[i]];
        uint64_t scaled = ((uint64_t)delta << 16) / (uint32_t)temperature_q16;
        uint32_t weight = 1u;
        if (scaled < 16u * 65536u) {
            uint64_t denominator = 65536u + scaled / 32u;
            uint32_t factor_q16 = (uint32_t)((1ull << 32) / denominator);
            uint32_t exp_q16 = 65536u;
            for (uint32_t step = 0u; step < 32u; step++)
                exp_q16 = (uint32_t)(((uint64_t)exp_q16 * factor_q16 +
                                      32768u) >> 16);
            if (exp_q16 != 0u) weight = exp_q16;
        }
        weights[i] = weight;
        if (UINT32_MAX - total < weight) total = UINT32_MAX;
        else total += weight;
    }
    *state = *state * 1664525u + 1013904223u;
    random_value = total == 0u ? 0u : *state % total;
    for (uint32_t i = 0; i < n; i++) {
        if (random_value < weights[i]) {
            *token_id = candidates[i];
            return QWEN_STREAM_OK;
        }
        random_value -= weights[i];
    }
    *token_id = candidates[n - 1u];
    return QWEN_STREAM_OK;
}

int qwen_runtime_stream_full_logits(const int32_t *hidden_q16,
                                    uint32_t vocab_rows,
                                    qwen_runtime_logit_fn fn, void *context)
{
    if (!hidden_q16 || !fn || vocab_rows == 0u ||
        vocab_rows > QWEN_RUNTIME_MAX_VOCAB_ROWS)
        return QWEN_STREAM_BAD_ARGUMENT;
    for (uint32_t row = 0u; row < vocab_rows; row++) {
        int32_t logit;
        int result = resident_full_q16_dot(
            "model.embed_tokens.weight",
            (uint64_t)row * QWEN_RUNTIME_HIDDEN_ELEMENTS,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, hidden_q16, &logit);
        if (result == QWEN_STREAM_UNSUPPORTED) {
            struct q16_dot_context dot = {
                hidden_q16, QWEN_RUNTIME_HIDDEN_ELEMENTS, 0
            };
            result = stream_bf16_limited(
                "model.embed_tokens.weight",
                (uint64_t)row * QWEN_RUNTIME_HIDDEN_ELEMENTS,
                QWEN_RUNTIME_HIDDEN_ELEMENTS, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                q16_dot_chunk, &dot);
            logit = sat_i32(dot.sum);
        }
        if (result != QWEN_STREAM_OK) return result;
        if (!fn(row, logit, context)) return QWEN_STREAM_IO;
    }
    return QWEN_STREAM_OK;
}

int qwen_runtime_check_limits(uint32_t context_tokens,
                              uint32_t generated_tokens,
                              uint32_t workspace_bytes,
                              uint32_t timeout_ms)
{
    if (context_tokens == 0u)
        return QWEN_STREAM_BAD_ARGUMENT;
    if (context_tokens > QWEN_RUNTIME_MAX_CONTEXT_TOKENS ||
        generated_tokens > QWEN_RUNTIME_MAX_GENERATED_TOKENS)
        return QWEN_STREAM_LIMIT;
    if (workspace_bytes < QWEN_RUNTIME_RESIDENT_CHUNK_BYTES ||
        workspace_bytes > QWEN_RUNTIME_STATIC_WORKSPACE_BYTES)
        return QWEN_STREAM_OOM;
    if (timeout_ms == 0u) return QWEN_STREAM_TIMEOUT;
    return QWEN_STREAM_OK;
}

void qwen_runtime_session_reset(void)
{
    g_cache_len = 0u;
    g_layer_cache_enabled = 0;
    g_cached_layer = UINT32_MAX;
    g_input_token_count = 0u;
    for (uint32_t i = 0u; i < QWEN_RUNTIME_MAX_TOKEN_IDS; i++)
        g_input_token_ids[i] = 0u;
    for (uint32_t i = 0u; i < QWEN_RUNTIME_MAX_BPE_SYMBOLS; i++) {
        g_bpe_symbols[i] = 0u;
        g_bpe_start[i] = 0u;
        g_bpe_length[i] = 0u;
        g_bpe_added[i] = UINT16_MAX;
    }
}

void qwen_runtime_restart(void)
{
    qwen_runtime_session_reset();
    /*
     * A failed index or short model read must not poison the next request.
     * Drop the resident file/cached index so a subsequent request performs a
     * fresh validated load rather than inheriting stale failure state.
     */
    if (g_model_fd >= 0) {
        close_fd(g_model_fd);
        g_model_fd = -1;
    }
    g_model_payload_start = 0u;
    g_model_ram_len = 0u;
    g_model_fully_resident = 0;
    g_model_cursor = 0u;
    g_model_cursor_valid = 0;
    g_resident_chunk_data = 0;
    g_index_length = 0u;
    g_index_state = 0;
    g_index_cached_name[0] = '\0';
    g_index_cached_name_length = 0u;
    g_index_cached_offset = 0u;
    g_index_cached_size = 0u;
    g_index_cache_valid = 0;
    g_resident_tensor_count = 0u;
    g_resident_chunk_length = 0u;
    g_resident_chunk_offset = 0u;
    g_resident_tensor_offset = 0u;
    g_resident_tensor_size = 0u;
    g_resident_name[0] = '\0';
    g_resident_state = QWEN_RESIDENT_UNINITIALIZED;
}

static void layer_name(char *dst, uint32_t layer, const char *suffix)
{
    static const char prefix[] = "model.layers.";
    uint32_t at = 0u, div = 1u, digits = 1u, value = layer;
    while (prefix[at]) { dst[at] = prefix[at]; at++; }
    while (value >= 10u) { value /= 10u; div *= 10u; digits++; }
    while (digits-- != 0u) {
        dst[at++] = (char)('0' + (layer / div) % 10u);
        div = div == 1u ? 1u : div / 10u;
    }
    while (*suffix) dst[at++] = *suffix++;
    dst[at] = '\0';
}

static int stream_q16_norm_named(const char *name, const int32_t *input,
                                 int32_t *output)
{
    struct q16_copy_context ctx;
    uint64_t squares = 0u;
    if (!name || !input || !output ||
        !stream_q16_vector(name, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                           g_final_norm_weight))
        return 0;
    for (uint32_t i = 0; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++) {
        uint64_t v = input[i] < 0 ? (uint64_t)(-input[i]) : (uint64_t)input[i];
        uint64_t sq = v != 0u && v > UINT64_MAX / v ? UINT64_MAX : v * v;
        squares = UINT64_MAX - squares < sq ? UINT64_MAX : squares + sq;
    }
    uint64_t scale = isqrt_u64(squares / QWEN_RUNTIME_HIDDEN_ELEMENTS + 1u);
    if (!scale) return 0;
    for (uint32_t i = 0; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
        output[i] = q16_mul(sat_i32(((int64_t)input[i] << 16) /
                                     (int64_t)scale), g_final_norm_weight[i]);
    (void)ctx;
    return 1;
}

static int q16_rmsnorm_weighted(const int32_t *input,
                                const int32_t *weight, int32_t *output)
{
    uint64_t squares = 0u;
    if (!input || !weight || !output)
        return 0;
    for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++) {
        uint64_t v = input[i] < 0 ? (uint64_t)(-input[i]) :
                                      (uint64_t)input[i];
        uint64_t sq = v != 0u && v > UINT64_MAX / v ? UINT64_MAX : v * v;
        squares = UINT64_MAX - squares < sq ? UINT64_MAX : squares + sq;
    }
    uint64_t scale = isqrt_u64(squares / QWEN_RUNTIME_HIDDEN_ELEMENTS + 1u);
    if (!scale) return 0;
    for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
        output[i] = q16_mul(sat_i32(((int64_t)input[i] << 16) /
                                     (int64_t)scale), weight[i]);
    return 1;
}

static int load_layer_q16_cache(uint32_t layer)
{
    char name[96];
    int result;
    if (g_cached_layer == layer)
        return QWEN_STREAM_OK;

    layer_name(name, layer, ".input_layernorm.weight");
    result = q16_matrix_load(name, 1u, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                             g_cached_input_norm);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.q_norm.weight");
    result = q16_matrix_load(name, 1u, QWEN_RUNTIME_HEAD_DIM,
                             g_cached_q_norm);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.k_norm.weight");
    result = q16_matrix_load(name, 1u, QWEN_RUNTIME_HEAD_DIM,
                             g_cached_k_norm);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.q_proj.weight");
    result = q16_matrix_load(name, QWEN_RUNTIME_Q_ELEMENTS,
                             QWEN_RUNTIME_HIDDEN_ELEMENTS, g_cached_q_weight);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.k_proj.weight");
    result = q16_matrix_load(name, QWEN_RUNTIME_KV_ELEMENTS,
                             QWEN_RUNTIME_HIDDEN_ELEMENTS, g_cached_k_weight);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.v_proj.weight");
    result = q16_matrix_load(name, QWEN_RUNTIME_KV_ELEMENTS,
                             QWEN_RUNTIME_HIDDEN_ELEMENTS, g_cached_v_weight);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.o_proj.weight");
    result = q16_matrix_load(name, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                             QWEN_RUNTIME_Q_ELEMENTS, g_cached_o_weight);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".post_attention_layernorm.weight");
    result = q16_matrix_load(name, 1u, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                             g_cached_post_norm);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".mlp.gate_proj.weight");
    result = q16_matrix_load(name, QWEN_RUNTIME_FFN_ELEMENTS,
                             QWEN_RUNTIME_HIDDEN_ELEMENTS,
                             g_cached_gate_weight);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".mlp.up_proj.weight");
    result = q16_matrix_load(name, QWEN_RUNTIME_FFN_ELEMENTS,
                             QWEN_RUNTIME_HIDDEN_ELEMENTS,
                             g_cached_up_weight);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".mlp.down_proj.weight");
    result = q16_matrix_load(name, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                             QWEN_RUNTIME_FFN_ELEMENTS,
                             g_cached_down_weight);
    if (result != QWEN_STREAM_OK) return result;

    g_cached_layer = layer;
    return QWEN_STREAM_OK;
}

static int layer_norm_named(const char *name, const int32_t *input,
                            int32_t *output, const int32_t *cached_weight)
{
    if (!g_layer_cache_enabled)
        return stream_q16_norm_named(name, input, output) == 1 ?
               QWEN_STREAM_OK : QWEN_STREAM_NOT_FOUND;
    return q16_rmsnorm_weighted(input, cached_weight, output) ?
           QWEN_STREAM_OK : QWEN_STREAM_LIMIT;
}

static int layer_vector_named(const char *name, uint32_t elements,
                              int32_t *output, const int32_t *cached_weight)
{
    if (!g_layer_cache_enabled)
        return stream_q16_vector(name, elements, output) ?
               QWEN_STREAM_OK : QWEN_STREAM_NOT_FOUND;
    for (uint32_t i = 0u; i < elements; i++) output[i] = cached_weight[i];
    return QWEN_STREAM_OK;
}

static int layer_projection_named(const char *name, uint32_t row,
                                  uint32_t columns, const int32_t *vector,
                                  int32_t *out, const int32_t *cached_weight)
{
    if (!g_layer_cache_enabled)
        return stream_q16_projection(name, row, columns, vector, out);
    return q16_cached_dot(cached_weight, (uint64_t)row * columns,
                          columns, vector, out);
}

static int layer_ffn_named(const char *name, uint32_t row, uint32_t columns,
                           const int32_t *vector, int32_t *out,
                           const int32_t *cached_weight)
{
    if (!g_layer_cache_enabled)
        return ffn_row_dot(name, row, columns, vector, out);
    return q16_cached_dot(cached_weight, (uint64_t)row * columns,
                          columns, vector, out);
}

static int stream_q16_projection(const char *name, uint32_t row,
                                 uint32_t columns, const int32_t *vector,
                                 int32_t *out)
{
    uint64_t start;
    int result;
    if (!name || !vector || !out || columns == 0u ||
        columns > QWEN_RUNTIME_Q_ELEMENTS)
        return QWEN_STREAM_BAD_ARGUMENT;

    start = (uint64_t)row * columns;
    if (start > UINT64_MAX / 2u)
        return QWEN_STREAM_LIMIT;
    result = resident_full_q16_dot(name, start, columns, vector, out);
    if (result != QWEN_STREAM_UNSUPPORTED)
        return result;

    struct q16_dot_context ctx;
    ctx.vector = vector;
    ctx.capacity = columns;
    ctx.sum = 0;
    result = stream_bf16_limited(name, start, columns,
                                 QWEN_RUNTIME_Q_ELEMENTS,
                                 q16_dot_chunk, &ctx);
    if (result == QWEN_STREAM_OK) *out = sat_i32(ctx.sum);
    return result;
}

static int runtime_checkpoint(qwen_runtime_checkpoint_fn checkpoint,
                              void *context)
{
    return checkpoint ? checkpoint(context) : QWEN_STREAM_OK;
}

#if defined(QWEN_GUEST_HIDDEN_DUMP)
static void dump_q16_vector(const char *name, const int32_t *values,
                            uint32_t count)
{
    print("[diagnostic] ");
    print(name);
    print("=");
    for (uint32_t i = 0u; i < count; i++) {
        if (i != 0u) print(",");
        print_i64((int64_t)values[i]);
    }
    print("\n");
}
#endif

/* One token through one decoder layer, operating on the HIDDEN-wide Q16
 * residual `hidden` (in/out). Writes this position's K/V into the persistent
 * per-layer cache at [layer][position] and attends causally over
 * [layer][0..position]. Shared by prefill (all positions) and decode (one). */
static int process_position(uint32_t layer, uint32_t position, int32_t *hidden,
                            qwen_runtime_checkpoint_fn checkpoint, void *context)
{
    char name[96];
    int result, checkpoint_result;
#if defined(QWEN_GUEST_PROFILE)
    uint64_t profile_start;
#endif
    if (position >= QWEN_RUNTIME_KV_CACHE_TOKENS)
        return QWEN_STREAM_LIMIT;
    if (g_layer_cache_enabled) {
        int cache_result = load_layer_q16_cache(layer);
        if (cache_result != QWEN_STREAM_OK) return cache_result;
    }
#if defined(QWEN_GUEST_PROFILE)
    profile_start = profile_now_ms();
#endif
    layer_name(name, layer, ".input_layernorm.weight");
    result = layer_norm_named(name, hidden, g_sequence_norm,
                              g_cached_input_norm);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.q_proj.weight");
    for (uint32_t r = 0u; r < QWEN_RUNTIME_Q_ELEMENTS; r++) {
        if ((r & 31u) == 0u) {
            checkpoint_result = runtime_checkpoint(checkpoint, context);
            if (checkpoint_result != QWEN_STREAM_OK)
                return checkpoint_result;
        }
        result = layer_projection_named(name, r,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, g_sequence_norm, &g_layer_q[r],
            g_cached_q_weight);
        if (result != QWEN_STREAM_OK) {
            runtime_stage("q projection failed", result);
            return result;
        }
    }
    if (position == 0u) print("[qwen] q projection complete\n");
    layer_name(name, layer, ".self_attn.k_proj.weight");
    for (uint32_t r = 0u; r < QWEN_RUNTIME_KV_ELEMENTS; r++) {
        if ((r & 31u) == 0u) {
            checkpoint_result = runtime_checkpoint(checkpoint, context);
            if (checkpoint_result != QWEN_STREAM_OK)
                return checkpoint_result;
        }
        result = layer_projection_named(name, r,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, g_sequence_norm, &g_layer_k[r],
            g_cached_k_weight);
        if (result != QWEN_STREAM_OK) {
            runtime_stage("k projection failed", result);
            return result;
        }
    }
    layer_name(name, layer, ".self_attn.v_proj.weight");
    for (uint32_t r = 0u; r < QWEN_RUNTIME_KV_ELEMENTS; r++) {
        if ((r & 31u) == 0u) {
            checkpoint_result = runtime_checkpoint(checkpoint, context);
            if (checkpoint_result != QWEN_STREAM_OK)
                return checkpoint_result;
        }
        result = layer_projection_named(name, r,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, g_sequence_norm, &g_layer_v[r],
            g_cached_v_weight);
        if (result != QWEN_STREAM_OK) {
            runtime_stage("v projection failed", result);
            return result;
        }
    }
#if defined(QWEN_GUEST_PROFILE)
    g_profile_totals.qkv_ms += profile_now_ms() - profile_start;
    profile_start = profile_now_ms();
#endif
    if (position == 0u) print("[qwen] qkv projections complete\n");
    layer_name(name, layer, ".self_attn.q_norm.weight");
    result = layer_vector_named(name, QWEN_RUNTIME_HEAD_DIM, g_q_norm_weight,
                                g_cached_q_norm);
    if (result != QWEN_STREAM_OK) return result;
    layer_name(name, layer, ".self_attn.k_norm.weight");
    result = layer_vector_named(name, QWEN_RUNTIME_HEAD_DIM, g_k_norm_weight,
                                g_cached_k_norm);
    if (result != QWEN_STREAM_OK ||
        !q16_head_norm(g_layer_q, g_q_norm_weight,
                       QWEN_RUNTIME_Q_HEADS, g_layer_q) ||
        !q16_head_norm(g_layer_k, g_k_norm_weight,
                       QWEN_RUNTIME_KV_HEADS, g_layer_k))
        return result != QWEN_STREAM_OK ? result : QWEN_STREAM_LIMIT;
    qwen_rope(g_layer_q, QWEN_RUNTIME_Q_HEADS, position);
    qwen_rope(g_layer_k, QWEN_RUNTIME_KV_HEADS, position);
    for (uint32_t i = 0u; i < QWEN_RUNTIME_KV_ELEMENTS; i++) {
        g_k_cache[layer][position][i] = g_layer_k[i];
        g_kv_cache[layer][position][i] = g_layer_v[i];
    }
    for (uint32_t qh = 0u; qh < QWEN_RUNTIME_Q_HEADS; qh++) {
        uint32_t kvh = qh / (QWEN_RUNTIME_Q_HEADS / QWEN_RUNTIME_KV_HEADS);
        if (!q16_attention_softmax(layer, g_layer_q, qh, kvh, position + 1u,
                           g_layer_attn))
            return QWEN_STREAM_LIMIT;
    }
#if defined(QWEN_GUEST_PROFILE)
    g_profile_totals.attention_ms += profile_now_ms() - profile_start;
    profile_start = profile_now_ms();
#endif
    layer_name(name, layer, ".self_attn.o_proj.weight");
    for (uint32_t r = 0u; r < QWEN_RUNTIME_HIDDEN_ELEMENTS; r++) {
        int32_t value;
        if ((r & 31u) == 0u) {
            checkpoint_result = runtime_checkpoint(checkpoint, context);
            if (checkpoint_result != QWEN_STREAM_OK)
                return checkpoint_result;
        }
        if (position == 0u && (r & 127u) == 0u) {
            print("[qwen] attention output row start=");
            print_u64(r);
            print("\n");
        }
        result = layer_projection_named(name, r,
            QWEN_RUNTIME_Q_ELEMENTS, g_layer_attn, &value,
            g_cached_o_weight);
        if (result != QWEN_STREAM_OK) {
            print("[qwen] attention output row=");
            print_u64(r);
            print("\n");
            runtime_stage("attention output projection failed", result);
            return result;
        }
        hidden[r] = sat_i32((int64_t)hidden[r] + value);
        g_ffn_gate[r] = value;
    }
#if defined(QWEN_GUEST_PROFILE)
    g_profile_totals.attention_output_ms += profile_now_ms() - profile_start;
    profile_start = profile_now_ms();
#endif
#if defined(QWEN_GUEST_HIDDEN_DUMP)
    if (layer == 11u && position == 39u) {
        dump_q16_vector("layer11.attention", g_ffn_gate,
                        QWEN_RUNTIME_HIDDEN_ELEMENTS);
        dump_q16_vector("layer11.attention_residual", hidden,
                        QWEN_RUNTIME_HIDDEN_ELEMENTS);
    }
#endif
    layer_name(name, layer, ".post_attention_layernorm.weight");
    result = layer_norm_named(name, hidden, g_sequence_norm,
                              g_cached_post_norm);
    if (result != QWEN_STREAM_OK) return result;
#if defined(QWEN_GUEST_HIDDEN_DUMP)
    if (layer == 11u && position == 39u)
        dump_q16_vector("layer11.post_attention_norm", g_sequence_norm,
                        QWEN_RUNTIME_HIDDEN_ELEMENTS);
#endif
    layer_name(name, layer, ".mlp.gate_proj.weight");
    for (uint32_t r = 0u; r < QWEN_RUNTIME_FFN_ELEMENTS; r++) {
        if ((r & 31u) == 0u) {
            checkpoint_result = runtime_checkpoint(checkpoint, context);
            if (checkpoint_result != QWEN_STREAM_OK)
                return checkpoint_result;
        }
        result = layer_ffn_named(name, r, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                                 g_sequence_norm, &g_ffn_gate[r],
                                 g_cached_gate_weight);
        if (result != QWEN_STREAM_OK) {
            runtime_stage("ffn gate projection failed", result);
            return result;
        }
    }
    layer_name(name, layer, ".mlp.up_proj.weight");
    for (uint32_t r = 0u; r < QWEN_RUNTIME_FFN_ELEMENTS; r++) {
        if ((r & 31u) == 0u) {
            checkpoint_result = runtime_checkpoint(checkpoint, context);
            if (checkpoint_result != QWEN_STREAM_OK)
                return checkpoint_result;
        }
        result = layer_ffn_named(name, r, QWEN_RUNTIME_HIDDEN_ELEMENTS,
                                 g_sequence_norm, &g_ffn_up[r],
                                 g_cached_up_weight);
        if (result != QWEN_STREAM_OK) {
            runtime_stage("ffn up projection failed", result);
            return result;
        }
        g_ffn_activation[r] = q16_mul(
            qwen_runtime_silu_q16(g_ffn_gate[r]), g_ffn_up[r]);
    }
#if defined(QWEN_GUEST_HIDDEN_DUMP)
    if (layer == 11u && position == 39u) {
        dump_q16_vector("layer11.mlp_gate", g_ffn_gate,
                        QWEN_RUNTIME_FFN_ELEMENTS);
        dump_q16_vector("layer11.mlp_up", g_ffn_up,
                        QWEN_RUNTIME_FFN_ELEMENTS);
        dump_q16_vector("layer11.mlp_activation", g_ffn_activation,
                        QWEN_RUNTIME_FFN_ELEMENTS);
    }
#endif
    layer_name(name, layer, ".mlp.down_proj.weight");
    for (uint32_t r = 0u; r < QWEN_RUNTIME_HIDDEN_ELEMENTS; r++) {
        int32_t value;
        if ((r & 31u) == 0u) {
            checkpoint_result = runtime_checkpoint(checkpoint, context);
            if (checkpoint_result != QWEN_STREAM_OK)
                return checkpoint_result;
        }
        result = layer_ffn_named(name, r, QWEN_RUNTIME_FFN_ELEMENTS,
                                 g_ffn_activation, &value,
                                 g_cached_down_weight);
        if (result != QWEN_STREAM_OK) {
            runtime_stage("ffn down projection failed", result);
            return result;
        }
#if defined(QWEN_GUEST_HIDDEN_DUMP)
        if (layer == 11u && position == 39u) g_sequence_norm[r] = value;
#endif
        hidden[r] = sat_i32((int64_t)hidden[r] + value);
    }
#if defined(QWEN_GUEST_PROFILE)
    g_profile_totals.mlp_ms += profile_now_ms() - profile_start;
#endif
#if defined(QWEN_GUEST_HIDDEN_DUMP)
    if (layer == 11u && position == 39u)
        dump_q16_vector("layer11.mlp_down", g_sequence_norm,
                        QWEN_RUNTIME_HIDDEN_ELEMENTS);
#endif
    return QWEN_STREAM_OK;
}


int qwen_runtime_stream_all_layers_controlled(
    const uint8_t *hidden_bf16, uint32_t token_count, int32_t *out,
    qwen_runtime_checkpoint_fn checkpoint, void *context)
{
    if (!hidden_bf16 || !out || token_count == 0u ||
        token_count > QWEN_RUNTIME_KV_CACHE_TOKENS)
        return QWEN_STREAM_BAD_ARGUMENT;
    if (qwen_runtime_resident_load() != QWEN_RESIDENT_CHUNKED)
        return QWEN_STREAM_IO;
    g_layer_cache_enabled = g_model_fully_resident && token_count >= 4u;
    g_cached_layer = UINT32_MAX;
#if defined(QWEN_GUEST_PROFILE)
    g_profile_totals = (struct qwen_profile_totals){0};
#endif
    for (uint32_t token = 0u; token < token_count; token++) {
        int checkpoint_result = runtime_checkpoint(checkpoint, context);
        if (checkpoint_result != QWEN_STREAM_OK) return checkpoint_result;
        const uint8_t *token_hidden = hidden_bf16 +
            (uint64_t)token * QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u;
        for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
            g_sequence_hidden[token][i] = qwen_runtime_bf16_to_q16(
                fixture_le16(token_hidden + i * 2u));
    }
    for (uint32_t layer = 0u; layer < QWEN_RUNTIME_LAYER_COUNT; layer++) {
        int checkpoint_result = runtime_checkpoint(checkpoint, context);
        if (checkpoint_result != QWEN_STREAM_OK) return checkpoint_result;
        print("[qwen] full layer start=");
        print_u64(layer);
        print("\n");
        for (uint32_t token = 0u; token < token_count; token++) {
            int result = process_position(layer, token,
                g_sequence_hidden[token], checkpoint, context);
            if (result != QWEN_STREAM_OK) return result;
        }
#if defined(QWEN_GUEST_HIDDEN_DUMP)
        {
            const int32_t *hidden = g_sequence_hidden[token_count - 1u];
            print("[diagnostic] layer_q16_");
            print_u64(layer);
            print("=");
            for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++) {
                if (i != 0u) print(",");
                print_i64((int64_t)hidden[i]);
            }
            print("\n");
        }
#endif
        print("[qwen] full layer complete=");
        print_u64(layer);
        print("\n");
    }
    /* Cache now holds token_count positions in every layer; decode appends
     * at token_count, token_count+1, ... */
    g_cache_len = token_count;
    for (uint32_t token = 0u; token < token_count; token++) {
        if (!stream_q16_norm_named("model.norm.weight",
                                   g_sequence_hidden[token],
                                   g_sequence_norm))
            return QWEN_STREAM_NOT_FOUND;
        for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
            out[token * QWEN_RUNTIME_HIDDEN_ELEMENTS + i] =
                g_sequence_norm[i];
    }
#if defined(QWEN_GUEST_PROFILE)
    profile_report("prefill");
#endif
    return QWEN_STREAM_OK;
}

int qwen_runtime_stream_all_layers(const uint8_t *hidden_bf16,
                                   uint32_t token_count, int32_t *out)
{
    return qwen_runtime_stream_all_layers_controlled(
        hidden_bf16, token_count, out, 0, 0);
}

int qwen_runtime_decode_step_controlled(
    const uint8_t *hidden_bf16, int32_t *out,
    qwen_runtime_checkpoint_fn checkpoint, void *context)
{
    if (!hidden_bf16 || !out) return QWEN_STREAM_BAD_ARGUMENT;
    if (qwen_runtime_resident_load() != QWEN_RESIDENT_CHUNKED)
        return QWEN_STREAM_IO;
    g_layer_cache_enabled = 0;
    g_cached_layer = UINT32_MAX;
    uint32_t position = g_cache_len;
    if (position == 0u) return QWEN_STREAM_BAD_ARGUMENT; /* prefill required */
    if (position >= QWEN_RUNTIME_KV_CACHE_TOKENS) return QWEN_STREAM_LIMIT;
#if defined(QWEN_GUEST_PROFILE)
    g_profile_totals = (struct qwen_profile_totals){0};
#endif
    /* Decode residual scratch: position is beyond the prefilled range, so this
     * row never clobbers a prefilled hidden. */
    int32_t *hidden = g_sequence_hidden[position];
    for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
        hidden[i] = qwen_runtime_bf16_to_q16(
            fixture_le16(hidden_bf16 + i * 2u));
    for (uint32_t layer = 0u; layer < QWEN_RUNTIME_LAYER_COUNT; layer++) {
        int checkpoint_result = runtime_checkpoint(checkpoint, context);
        if (checkpoint_result != QWEN_STREAM_OK) return checkpoint_result;
        print("[qwen] full layer start=");
        print_u64(layer);
        print("\n");
        int result = process_position(layer, position, hidden,
                                      checkpoint, context);
        if (result != QWEN_STREAM_OK) return result;
        print("[qwen] full layer complete=");
        print_u64(layer);
        print("\n");
    }
    g_cache_len = position + 1u;
    if (!stream_q16_norm_named("model.norm.weight", hidden, g_sequence_norm))
        return QWEN_STREAM_NOT_FOUND;
    for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
        out[i] = g_sequence_norm[i];
#if defined(QWEN_GUEST_PROFILE)
    profile_report("decode");
#endif
    return QWEN_STREAM_OK;
}

int qwen_runtime_fixture_infer(void)
{
    int fixture_fd = open_ro("/QWENFIX.BF1");
    uint8_t fixture_prefix[8];
    if (fixture_fd < 0 || !read_exact(fixture_fd, fixture_prefix, sizeof(fixture_prefix)))
        return 0;
    uint64_t fixture_header_len = le64(fixture_prefix);
    if (fixture_header_len == 0 || fixture_header_len > 1024 ||
        !read_exact(fixture_fd, g_header, (uint32_t)fixture_header_len) ||
        !contains_token(g_header, (uint32_t)fixture_header_len, "\"dtype\":\"BF16\"")) {
        close_fd(fixture_fd);
        return 0;
    }
    /*
     * The fixture stores the two input embedding values followed by a 2x2
     * output matrix. Read and decode those bytes rather than duplicating the
     * expected weights in the executable; otherwise this would only test the
     * header path.
     */
    uint8_t payload[12];
    if (!read_exact(fixture_fd, payload, sizeof(payload))) {
        close_fd(fixture_fd);
        return 0;
    }
    close_fd(fixture_fd);
    static int32_t hidden[2];
    static int32_t logits[2];
    int32_t normalized[2];
    /*
     * This is intentionally the tiny fixture path, not a model shortcut:
     * payload[0..3] is the input slice and payload[4..11] is the indexed
     * 2x2 lm_head slice described by the fixture safetensors header.
     */
    if (!qwen_runtime_bf16_matvec(payload + 4u, payload, 2u, 2u, hidden) ||
        !qwen_runtime_bf16_rmsnorm(payload, payload, 2u, 1, normalized))
        return 0;
    logits[0] = hidden[0] >> 16;
    logits[1] = hidden[1] >> 16;
    /* Expected Qwen-style next-token head result: token 1, logits [1, 2]. */
    return qwen_runtime_bf16_to_q16(0x3f80u) == 65536 &&
           normalized[0] == 41448 && normalized[1] == 82897 &&
           logits[0] == 1 &&
           logits[1] == 2 ? 1 : 0;
}


void qwen_runtime_fixture_dump(int32_t *out_hidden, int32_t *out_logits) {
    int fixture_fd = open_ro("/QWENFIX.BF1");
    uint8_t fixture_prefix[8];
    if (fixture_fd < 0 || !read_exact(fixture_fd, fixture_prefix, sizeof(fixture_prefix)))
        return;
    uint64_t fixture_header_len = le64(fixture_prefix);
    if (fixture_header_len == 0 || fixture_header_len > 1024 ||
        !read_exact(fixture_fd, g_header, (uint32_t)fixture_header_len) ||
        !contains_token(g_header, (uint32_t)fixture_header_len, "\"dtype\":\"BF16\"")) {
        close_fd(fixture_fd);
        return;
    }
    uint8_t payload[12];
    if (!read_exact(fixture_fd, payload, sizeof(payload))) {
        close_fd(fixture_fd);
        return;
    }
    close_fd(fixture_fd);
    int32_t hidden[2];
    int32_t logits[2];
    int32_t normalized[2];
    if (!qwen_runtime_bf16_matvec(payload + 4u, payload, 2u, 2u, hidden) ||
        !qwen_runtime_bf16_rmsnorm(payload, payload, 2u, 1, normalized))
        return;
    logits[0] = hidden[0] >> 16;
    logits[1] = hidden[1] >> 16;
    
    out_hidden[0] = hidden[0];
    out_hidden[1] = hidden[1];
    out_logits[0] = logits[0];
    out_logits[1] = logits[1];
}
