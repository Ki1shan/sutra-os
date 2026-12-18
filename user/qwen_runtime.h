#ifndef SUTRA_QWEN_RUNTIME_H
#define SUTRA_QWEN_RUNTIME_H

#include <stdint.h>

/* Runs a bounded, read-only safetensors/BF16 package self-test. */
int qwen_runtime_probe(void);

/* Results for a bounded lookup/slice check against /MODEL.IDX. */
enum qwen_runtime_index_result {
    QWEN_INDEX_OK = 1,
    QWEN_INDEX_NOT_FOUND = 0,
    QWEN_INDEX_MALFORMED = -1,
    QWEN_INDEX_SLICE_OUT_OF_RANGE = -2,
    QWEN_INDEX_OFFSET_UNREPRESENTABLE = -3
};

/* Phase 3 bounded resident limits. The complete package is larger than the
 * guest workspace, so weights are resident one aligned chunk at a time. A
 * chunk is retained across tensor-row calls; the model is never read through
 * a FAT16 directory walk for every BF16 element. */
#define QWEN_RUNTIME_HIDDEN_ELEMENTS 1024u
#define QWEN_RUNTIME_FFN_ELEMENTS 3072u
#define QWEN_RUNTIME_STREAM_CHUNK_ELEMENTS 1024u
#define QWEN_RUNTIME_STREAM_CHUNK_BYTES \
    (QWEN_RUNTIME_STREAM_CHUNK_ELEMENTS * 2u)
#define QWEN_RUNTIME_Q_HEADS 16u
#define QWEN_RUNTIME_KV_HEADS 8u
/* Qwen3-0.6B uses 128-wide rotary heads (not the 64-wide head used by
 * earlier development fixtures). */
#define QWEN_RUNTIME_HEAD_DIM 128u
#define QWEN_RUNTIME_Q_ELEMENTS \
    (QWEN_RUNTIME_Q_HEADS * QWEN_RUNTIME_HEAD_DIM)
#define QWEN_RUNTIME_KV_ELEMENTS \
    (QWEN_RUNTIME_KV_HEADS * QWEN_RUNTIME_HEAD_DIM)
#define QWEN_RUNTIME_LAYER_COUNT 28u
#define QWEN_RUNTIME_MAX_CONTEXT_TOKENS 32768u
#define QWEN_RUNTIME_MAX_KV_TOKENS QWEN_RUNTIME_MAX_CONTEXT_TOKENS
/* Cross-step KV-cache bound. Persistent per-layer K/V is [LAYER][CACHE][KV]
 * int32 = 28*2048*1024*4*2 ~= 468MB (demand-paged .bss; only touched rows cost
 * RAM). This accommodates the full agent tool preamble plus generated output
 * in the 2 GiB chunked-model profile. 32768 would be ~7.5GB. */
#define QWEN_RUNTIME_KV_CACHE_TOKENS 2048u
#define QWEN_RUNTIME_MAX_GENERATED_TOKENS 32768u
/* Boot must remain responsive; full FFN/attention diagnostics run only when
 * a native request exercises the production transformer path. */
#define QWEN_RUNTIME_BOOT_DIAGNOSTICS 0u
/* The lm-head is streamed row-by-row; this is the Qwen3 vocabulary bound,
 * not a promise that all rows fit in static memory. */
#define QWEN_RUNTIME_MAX_VOCAB_ROWS 151936u
#define QWEN_RUNTIME_EOS_TOKEN 151645u
#define QWEN_RUNTIME_MAX_TOKEN_IDS QWEN_RUNTIME_MAX_CONTEXT_TOKENS
#define QWEN_RUNTIME_BPE_MAX_BYTES 16384u
#define QWEN_RUNTIME_MAX_BPE_SYMBOLS 8192u
#define QWEN_RUNTIME_MAX_BPE_VOCAB_ENTRIES 151936u
#define QWEN_RUNTIME_MAX_BPE_MERGES 151387u
#define QWEN_RUNTIME_STATIC_WORKSPACE_BYTES (768u * 1024u)
#define QWEN_RUNTIME_RESIDENT_CHUNK_BYTES (64u * 1024u)

enum qwen_runtime_resident_state {
    QWEN_RESIDENT_UNINITIALIZED = 0,
    QWEN_RESIDENT_CHUNKED = 1,
    QWEN_RESIDENT_FAILED = -1
};

/*
 * Tokenizer table contract.  The guest does not parse tokenizer.json; it does not normalize
 * input ("does not normalize input") with its Unicode NFC normalizer, or implement the Qwen regex pre-tokenizer.  A
 * caller may pass one NFC-normalized, pre-tokenized UTF-8 segment only after
 * provisioning deterministic tables generated from that tokenizer.json.
 * Missing any required flag is QWEN_STREAM_UNSUPPORTED, never an implicit
 * tokenizer success.
 */
#define QWEN_RUNTIME_TOKENIZER_TABLES_GENERATED 0x01u
#define QWEN_RUNTIME_TOKENIZER_BYTE_BPE         0x02u
#define QWEN_RUNTIME_TOKENIZER_INPUT_NFC       0x04u
#define QWEN_RUNTIME_TOKENIZER_INPUT_PRETOKENIZED 0x08u
#define QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS \
    (QWEN_RUNTIME_TOKENIZER_TABLES_GENERATED | \
     QWEN_RUNTIME_TOKENIZER_BYTE_BPE | \
     QWEN_RUNTIME_TOKENIZER_INPUT_NFC | \
     QWEN_RUNTIME_TOKENIZER_INPUT_PRETOKENIZED)

/* Fixed-point exp(-x) is clamped at 12, where the omitted probability is
 * below 0.000007; the polynomial is an engineering approximation, not a
 * claim of bit-identical BF16 output. */
#define QWEN_RUNTIME_SOFTMAX_CLAMP_Q16 (12 * 65536)
#define QWEN_RUNTIME_SOFTMAX_MAX_ERROR_Q16 512u

enum qwen_runtime_stream_result {
    QWEN_STREAM_OK = 1,
    QWEN_STREAM_BAD_ARGUMENT = -4,
    QWEN_STREAM_LIMIT = -5,
    QWEN_STREAM_IO = -6,
    QWEN_STREAM_MALFORMED = -7,
    QWEN_STREAM_NOT_FOUND = -8,
    QWEN_STREAM_OFFSET = -9,
    QWEN_STREAM_UNSUPPORTED = -10,
    QWEN_STREAM_OOM = -11,
    QWEN_STREAM_TIMEOUT = -12,
    QWEN_STREAM_RESTART_REQUIRED = -13,
    QWEN_STREAM_EOS = 2
};

typedef int (*qwen_runtime_bf16_chunk_fn)(uint32_t element_offset,
                                           const uint8_t *bytes,
                                           uint32_t elements,
                                           void *context);

/* A marker is emitted only after a token has been selected.  It is therefore
 * truthful streaming output, rather than a prompt or an inference claim. */
typedef int (*qwen_runtime_token_fn)(uint32_t token_id, void *context);
typedef int (*qwen_runtime_logit_fn)(uint32_t token_id, int32_t logit_q16,
                                     void *context);

/* Called at bounded points during the full transformer walk.  Returning
 * QWEN_STREAM_OK continues; any other result aborts the walk. */
typedef int (*qwen_runtime_checkpoint_fn)(void *context);

/*
 * A tokenizer is supplied as read-only, generated tables.  Keeping the
 * tables outside the runtime avoids malloc and makes malformed packages
 * rejectable before any token is emitted.  `symbols` are GPT-2 byte-level
 * symbols (0..255 map to bytes; 256..511 are the reversible unicode
 * extension), so this executes the same merge algorithm as tokenizer.json.
 */
struct qwen_runtime_token_entry {
    const uint16_t *symbols;
    uint16_t length;
    uint32_t token_id;
};
struct qwen_runtime_merge {
    /* For one-symbol pairs, initialize left/right.  Generated tables for
     * merged multi-symbol pieces use the *_symbols fields. */
    uint16_t left;
    uint16_t right;
    uint32_t rank;
    const uint16_t *left_symbols;
    uint16_t left_length;
    const uint16_t *right_symbols;
    uint16_t right_length;
};
struct qwen_runtime_tokenizer {
    const struct qwen_runtime_token_entry *vocab;
    uint32_t vocab_count;
    const struct qwen_runtime_merge *merges;
    uint32_t merge_count;
    const struct qwen_runtime_token_entry *added_tokens;
    uint32_t added_count;
    uint32_t flags;
};

/*
 * Read BF16 elements from MODEL.BF1 in bounded windows. `element_offset` and
 * `elements` are tensor-relative; the callback offset is relative to this
 * request, sees at most 1024 elements, and must not retain the window. In
 * full-resident mode the callback reads directly from the model buffer;
 * otherwise it reads from the shared resident window. A request is bounded
 * to one 1024-element hidden vector.
 */
int qwen_runtime_stream_bf16(const char *name, uint64_t element_offset,
                             uint32_t elements, qwen_runtime_bf16_chunk_fn fn,
                             void *context);

/* Prepare the indexed model and retain its bounded resident-chunk state.
 * QWEN_RESIDENT_CHUNKED is an explicit Phase-3 result: the complete package
 * cannot fit in the static userspace workspace and is therefore processed
 * layer-by-layer from resident chunks. */
int qwen_runtime_resident_load(void);
int qwen_runtime_resident_status(void);

/*
 * Compute one projection row against a 1024-element hidden vector. The row is
 * read 64 elements at a time, so the projection matrix is never allocated.
 */
int qwen_runtime_stream_projection_dot(const char *name, uint32_t row,
                                       uint32_t columns,
                                       const uint8_t *hidden_bf16,
                                       int32_t *out);

/* Bounded layer-0 FFN/SwiGLU gate: gate/up rows are streamed against the
 * hidden row and one down row is streamed against the 3072-element result. */
int qwen_runtime_stream_ffn_swiglu(const uint8_t *hidden_bf16,
                                   int32_t *out);

/* One-token layer-0 gate. Q/K/V rows, per-head Q/K normalization, fixed-point
 * RoPE/softmax, GQA, and the attention residual are all bounded above. */
int qwen_runtime_stream_transformer_gate(const uint8_t *hidden_bf16,
                                         int32_t *out);
void qwen_runtime_stream_reset(void);

/*
 * Run the bounded layer-0 gate for one successive token, final-RMS-normalize
 * it, and select the largest tied-embedding row.  This is intentionally
 * limited to the configured bounded cache/vocabulary and layer zero.
 * `eos_token` is returned as QWEN_STREAM_EOS and is not emitted.
 */
int qwen_runtime_stream_greedy_token(const uint8_t *hidden_bf16,
                                     uint32_t vocab_rows, uint32_t eos_token,
                                     uint32_t *token_id);

/* Generate at most max_tokens markers, stopping before EOS. */
int qwen_runtime_stream_generate(const uint8_t *hidden_bf16,
                                 uint32_t token_count, uint32_t vocab_rows,
                                 uint32_t eos_token, qwen_runtime_token_fn fn,
                                 void *context);

/* Validate/copy caller-provided token IDs without allocating a tokenizer.
 * This is the guest integration contract when the host has tokenized input. */
int qwen_runtime_set_token_ids(const uint32_t *token_ids, uint32_t count,
                               uint32_t vocab_rows);

/*
 * Decode the bounded guest BPE wire format:
 * "QBPE1\0\0\0", followed by little-endian uint32 token IDs.  The wire
 * format intentionally carries IDs rather than pretending to parse arbitrary
 * tokenizer.json; malformed/truncated data is rejected.
 */
int qwen_runtime_decode_bpe_ids(const uint8_t *serialized, uint32_t bytes,
                                uint32_t vocab_rows, uint32_t *token_ids,
                                uint32_t capacity, uint32_t *count);

/*
 * Execute byte-level BPE over one caller-pretokenized UTF-8 segment using
 * bounded generated tables.  This is the complete guest boundary: it does
 * not normalize, apply tokenizer.json's regex pre-tokenizer, or parse JSON.
 * The caller must set all QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS and must
 * provision tables generated from the checked-in tokenizer.json. Invalid
 * tables/input return MALFORMED; absent provisioning/flags return
 * QWEN_STREAM_UNSUPPORTED.
 */
int qwen_runtime_tokenize_utf8(const uint8_t *utf8, uint32_t bytes,
                               const struct qwen_runtime_tokenizer *tokenizer,
                               uint32_t *token_ids, uint32_t capacity,
                               uint32_t *count);

/*
 * Load a host-generated SUTOK1 tokenizer table (scripts/build_tokenizer_tables.py)
 * into `out`, backed by the runtime's own static storage (no allocation). The
 * blob is fully bounds-checked; a malformed/oversized table returns
 * QWEN_STREAM_MALFORMED and `out` must not be used. QWEN_STREAM_OK on success.
 */
int qwen_runtime_load_tokenizer(const uint8_t *blob, uint32_t len,
                                struct qwen_runtime_tokenizer *out);

/*
 * Encode arbitrary UTF-8 text: run the Qwen/GPT-2 pre-tokenizer split, byte-BPE
 * each piece, and set the concatenated ids as the runtime input. ASCII (English
 * + code) is bit-exact; a byte >= 0x80 needs the Unicode category tables of a
 * later stage and returns QWEN_STREAM_UNSUPPORTED (never a wrong split).
 */
int qwen_runtime_encode_text(const uint8_t *utf8, uint32_t bytes,
                             const struct qwen_runtime_tokenizer *tokenizer,
                             uint32_t *token_ids, uint32_t capacity,
                             uint32_t *count);

/*
 * Decode token ids back to UTF-8 bytes (inverse byte-level mapping). Writes at
 * most `capacity` bytes; QWEN_STREAM_NOT_FOUND if an id is absent from the
 * table, QWEN_STREAM_LIMIT if the output would overflow.
 */
int qwen_runtime_decode_tokens(const struct qwen_runtime_tokenizer *tokenizer,
                               const uint32_t *token_ids, uint32_t count,
                               uint8_t *out, uint32_t capacity,
                               uint32_t *out_len);

/* Integer top-k sampler over streamed/full-vocabulary logits. */
int qwen_runtime_sample_logits(const int32_t *logits, uint32_t vocab_rows,
                               uint32_t top_k, int32_t temperature_q16,
                               uint32_t *state, uint32_t *token_id);

/* SiLU activation for signed Q16.16 inputs. */
int32_t qwen_runtime_silu_q16(int32_t value);
/* Compute sine and cosine for a Q16.16 radian angle with range reduction. */
int qwen_runtime_sincos_q16(int32_t angle, int32_t *sine, int32_t *cosine);

/* Execute all 28 decoder layers with streamed per-layer names and causal
 * bounded softmax. `out` receives token_count * HIDDEN_ELEMENTS Q16 values. */
int qwen_runtime_stream_all_layers(const uint8_t *hidden_bf16,
                                   uint32_t token_count, int32_t *out);
int qwen_runtime_stream_all_layers_controlled(
    const uint8_t *hidden_bf16, uint32_t token_count, int32_t *out,
    qwen_runtime_checkpoint_fn checkpoint, void *context);

/* Incremental decode of ONE new token. Requires a prior
 * qwen_runtime_stream_all_layers_controlled (prefill) that populated the
 * persistent per-layer K/V cache; this pushes the single BF16 token embedding
 * (HIDDEN_ELEMENTS) through all 28 layers reading cached K/V for positions
 * 0..len-1, appends its own K/V at position len, and writes HIDDEN_ELEMENTS
 * final-norm Q16 values to `out`. Mathematically identical to a full recompute
 * of the whole sequence (causal masking makes cached K/V bit-identical), but
 * O(1) in sequence length instead of O(n). */
int qwen_runtime_decode_step_controlled(
    const uint8_t *hidden_bf16, int32_t *out,
    qwen_runtime_checkpoint_fn checkpoint, void *context);

/* Stream every tied-embedding row; unlike greedy_token this never discards
 * non-winning logits. */
int qwen_runtime_stream_full_logits(const int32_t *hidden_q16,
                                    uint32_t vocab_rows,
                                    qwen_runtime_logit_fn fn, void *context);

/* Static-budget API status.  A timeout is reported by the caller that owns
 * the deadline; restart clears all cache/tokenizer state. */
int qwen_runtime_check_limits(uint32_t context_tokens,
                              uint32_t generated_tokens,
                              uint32_t workspace_bytes,
                              uint32_t timeout_ms);
/* Clear per-request KV/token state while retaining a validated resident model.
 * Chat and Terminal call this between turns; it must not reread MODEL.BF1. */
void qwen_runtime_session_reset(void);
/* Full recovery reset: clear session state and discard the model/index handles. */
void qwen_runtime_restart(void);

/*
 * Validate a byte slice within a named tensor and return its absolute file
 * offset (8-byte safetensors length + JSON header + tensor data offset).
 * No bytes are read and all arithmetic is checked before SYS_FILE_SEEK use.
 */
int qwen_runtime_validate_indexed_slice(const char *name,
                                        uint64_t payload_base,
                                        uint64_t slice_offset,
                                        uint64_t slice_size,
                                        uint64_t *absolute_offset);

/*
 * Freestanding BF16 kernels. Values use signed Q16.16, input tensors are
 * little-endian BF16 bytes, and all dimensions are deliberately bounded.
 * Products are reduced to Q16.16 and accumulated in checked signed 64-bit
 * storage before the final Q16.16 saturation. RMS squares use checked
 * unsigned 64-bit Q32.32 storage. These wider accumulators keep a full
 * 1024-element hidden vector safe without silently truncating it. These
 * routines do not use floating point or SIMD instructions.
 */
#define QWEN_RUNTIME_MAX_ELEMENTS QWEN_RUNTIME_HIDDEN_ELEMENTS
int32_t qwen_runtime_bf16_to_q16(uint16_t bits);
int qwen_runtime_bf16_vector_dot(const uint8_t *a, const uint8_t *b,
                                 uint32_t elements, int32_t *out);
int qwen_runtime_bf16_matvec(const uint8_t *matrix, const uint8_t *vector,
                             uint32_t rows, uint32_t columns, int32_t *out);
int qwen_runtime_bf16_rmsnorm(const uint8_t *input, const uint8_t *weight,
                              uint32_t elements, int32_t epsilon_q16,
                              int32_t *out);

/* Tiny deterministic guest gate; deliberately not the production model path. */
int qwen_runtime_fixture_infer(void);

#endif
