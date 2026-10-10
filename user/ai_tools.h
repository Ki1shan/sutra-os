#ifndef SUTRA_AI_TOOLS_H
#define SUTRA_AI_TOOLS_H

/*
 * user/ai_tools.h — the SUTRA tool registry.
 *
 * The closed, explicit set of operations an AI-originated action may name. The
 * model can invoke nothing else: there is no "run shell command" tool and no
 * escape to a raw syscall number. Registry entries are DATA (this file plus
 * ai_tools.c, pure and host-testable); the implementations live in a separate
 * module (user/ai_exec.c for the real OS, tests/kernel/stub_ai_exec.c for the
 * host test), so "every registered tool has an implementation" is checked by the
 * linker and by tests/kernel/test_ai_tools.c.
 *
 * A registry entry declares the capability its implementation needs. That check
 * is an early, advisory refusal — the kernel re-checks capabilities at
 * syscall_dispatch when the tool actually issues its syscall, and that check is
 * the only thing that authorizes anything (see kernel/security/capability.c).
 */

#include <stdint.h>
#include "ai_ast.h"

/* Stable tool opcodes. Never reused once retired: a stale model or log entry
 * must never silently mean a different tool. Grouped by subsystem. */
#define AI_OP_FS_READ        1u
#define AI_OP_FS_WRITE       2u
#define AI_OP_FS_EXISTS      3u
#define AI_OP_WS_LIST        4u
#define AI_OP_FS_EDIT        5u
#define AI_OP_FS_PATCH       6u
#define AI_OP_FS_ROLLBACK    7u
#define AI_OP_FS_MKDIR       8u
#define AI_OP_FS_APPEND      9u
#define AI_OP_FS_GLOB       14u
#define AI_OP_FS_GREP       15u
#define AI_OP_FS_DELETE     16u   /* move to Recycle Bin (reversible)            */
#define AI_OP_FS_RENAME     17u   /* rename/move (relink, no data copy)          */
#define AI_OP_BIN_RESTORE   18u   /* restore a Bin item to its original path     */
#define AI_OP_BIN_EMPTY     19u   /* permanently erase the whole Bin (frees space)*/
#define AI_OP_SYS_OBSERVE   10u
#define AI_OP_SYS_INSPECT   11u
#define AI_OP_SYS_SCREEN    12u
#define AI_OP_SYS_CONTEXT   13u
#define AI_OP_PROC_SPAWN    20u
#define AI_OP_PROC_WAIT     21u
#define AI_OP_PROC_POLL     22u
#define AI_OP_WEB_SEARCH    30u
#define AI_OP_WEB_FETCH     31u
#define AI_OP_WEB_READ      32u
#define AI_OP_PKG_DISCOVER  40u
#define AI_OP_PKG_INSTALL   41u
#define AI_OP_PKG_REMOVE    42u
#define AI_OP_BUILD_INVOKE  50u
#define AI_OP_TEST_RUN      51u
#define AI_OP_BUILD_LOG     52u
#define AI_OP_DIAG_CAPTURE  53u
#define AI_OP_DIAG_PARSE    54u
#define AI_OP_STATIC_CHECK  55u
#define AI_OP_FORMAT_RUN    56u
#define AI_OP_DEBUG_RUN     57u
#define AI_OP_ARTIFACT_INFO 58u
#define AI_OP_DIFF_PREVIEW  59u
#define AI_OP_PROJ_DETECT   60u
#define AI_OP_PROJ_DEPS     61u
#define AI_OP_VCS_INSPECT   62u
#define AI_OP_PROC_KILL     70u

/* Result / error taxonomy. Every one of these is a REAL outcome reported to the
 * model and the operator; none of them is ever reported as success. */
#define AI_E_OK               0
#define AI_E_NOT_IMPLEMENTED  1   /* registered, backing OS capability absent   */
#define AI_E_UNSUPPORTED      2   /* the OS cannot express this operation       */
#define AI_E_DENIED           3   /* capability/policy refused it               */
#define AI_E_IO               4
#define AI_E_NOENT            5
#define AI_E_EXISTS           6   /* VFS create-only: it will not overwrite     */
#define AI_E_BUSY             7   /* single VFS write staging buffer            */
#define AI_E_INVAL            8
#define AI_E_NOSPC            9
#define AI_E_VERIFY          10   /* the action ran but verification disagreed  */

/* Mutation policy classes. A tool's class is part of the published policy word,
 * so the host bridge can require operator confirmation without inferring risk
 * from a tool name or capability bit. */
#define AI_RISK_READ_ONLY              0u
#define AI_RISK_REVERSIBLE_WORKSPACE   1u
#define AI_RISK_IRREVERSIBLE_WORKSPACE 2u
#define AI_RISK_SYSTEM_MUTATION        3u
#define AI_RISK_NETWORK_OPERATION      4u
#define AI_RISK_SECURITY_POLICY        5u

/* Bounded policy values. These are enforcement ceilings, not performance hints:
 * handlers refuse payloads above max_bytes and the host bridge bounds its wait
 * for the corresponding result to timeout_ms. */
#define AI_POLICY_MAX_BYTES_DEFAULT 8192u
#define AI_POLICY_READ_MAX_BYTES    200u
#define AI_POLICY_TIMEOUT_MS_DEFAULT 5000u

/*
 * Bounded native-inference protocol. This is deliberately separate from the
 * AST tool protocol: token IDs are binary data and cannot be represented by a
 * bounded ASCII tool argument. The guest executes the bounded production
 * runtime when the model package is present; fixture inference is never a
 * fallback for this protocol.
 */
#define AI_NATIVE_MAGIC0 'S'
#define AI_NATIVE_MAGIC1 'U'
#define AI_NATIVE_MAGIC2 'T'
#define AI_NATIVE_MAGIC3 'N'
#define AI_NATIVE_VERSION 1u
#define AI_NATIVE_MAX_TOKENS 256u
#define AI_NATIVE_MAX_PROMPT_ID 64u
#define AI_NATIVE_MAX_PACKET 2048u

enum ai_native_kind {
    AI_NATIVE_REQUEST = 1u,
    AI_NATIVE_CANCEL = 2u,
    AI_NATIVE_TOKEN = 3u,
    AI_NATIVE_DONE = 4u,
    AI_NATIVE_ERROR = 5u
};

enum ai_native_input {
    AI_NATIVE_INPUT_TOKENS = 1u,
    AI_NATIVE_INPUT_PROMPT_ID = 2u
};

enum ai_native_status {
    AI_NATIVE_STATUS_OK = 0u,
    AI_NATIVE_STATUS_NOT_IMPLEMENTED = 1u,
    AI_NATIVE_STATUS_BACKEND_UNAVAILABLE = 2u,
    AI_NATIVE_STATUS_CANCELLED = 3u,
    AI_NATIVE_STATUS_TIMEOUT = 4u,
    AI_NATIVE_STATUS_OOM = 5u,
    AI_NATIVE_STATUS_ERROR = 6u,
    AI_NATIVE_STATUS_INVALID = 7u,
    /* Bounded native-runtime milestones. These are reports, never tokens. */
    AI_NATIVE_STATUS_STAGE_PROJECTION = 8u,
    AI_NATIVE_STATUS_STAGE_FFN = 9u,
    AI_NATIVE_STATUS_STAGE_ONE_LAYER = 10u,
    AI_NATIVE_STATUS_RESTART_REQUIRED = 11u,
    AI_NATIVE_STATUS_STAGE_FULL_LAYERS = 12u
};
#define AI_NATIVE_STATUS_MODEL_UNAVAILABLE AI_NATIVE_STATUS_BACKEND_UNAVAILABLE
#define AI_NATIVE_STATUS_MAX AI_NATIVE_STATUS_STAGE_FULL_LAYERS

typedef struct {
    uint32_t request_id;
    uint8_t input_kind;
    uint16_t token_count;
    uint32_t token_ids[AI_NATIVE_MAX_TOKENS];
    uint16_t prompt_id_len;
    char prompt_id[AI_NATIVE_MAX_PROMPT_ID + 1u];
    uint32_t max_new_tokens;
    uint32_t timeout_ms;
} ai_native_request_t;

/*
 * The guest's bounded production contract accepts one token in `token_ids`,
 * one through eight generated tokens, and a non-zero timeout. It reports
 * projection/FFN milestones and emits tokens selected by the real runtime.
 * Prompt IDs and multi-token context remain explicitly unavailable.
 */

typedef struct {
    uint32_t request_id;
    uint8_t kind;
    uint8_t status;
    uint32_t token_id;
    uint32_t emitted;
    char detail[AI_STR_MAX + 1u];
} ai_native_response_t;

/* Encode/decode one complete bounded packet.  Return 0 on malformed input or
 * insufficient output space; otherwise return the packet length. */
uint32_t ai_native_encode_request(const ai_native_request_t *r,
                                  uint8_t *out, uint32_t cap);
uint32_t ai_native_encode_cancel(uint32_t request_id, uint8_t *out, uint32_t cap);
uint32_t ai_native_decode(const uint8_t *buf, uint32_t len,
                          ai_native_request_t *request, uint32_t *cancel_id);
uint32_t ai_native_encode_response(const ai_native_response_t *r,
                                   uint8_t *out, uint32_t cap);
uint32_t ai_native_decode_response(const uint8_t *buf, uint32_t len,
                                   ai_native_response_t *response);
const char *ai_native_status_name(uint8_t status);

typedef struct {
    int      err;
    uint32_t n_out;
    char     out[AI_STR_MAX + 1];
} ai_result_t;

/* Declared OUTPUT SCHEMA. Deliberately coarse, because the wire carries one
 * bounded ASCII string and claiming a richer structure than that would be a lie.
 * AI_OUT_KV means the text begins with `key=value`, which is machine-parseable;
 * AI_OUT_TEXT means it is prose or file bytes and must be read, not parsed. */
#define AI_OUT_NONE  0u   /* produces no output text at all                     */
#define AI_OUT_TEXT  1u   /* free-form printable ASCII                          */
#define AI_OUT_KV    2u   /* starts with `key=value`                            */

/* Declared FAILURE SEMANTICS: a bitmask over the AI_E_* codes above. Bit n set
 * means "this tool can really return code n". AI_E_OK is never a member — a
 * success is not a failure mode. */
#define AI_ERRBIT(e) (1u << (e))

typedef int (*ai_handler_fn)(const ai_arg_t *args, ai_result_t *out);

typedef struct {
    const char   *name;            /* "fs.read" — what the model sees          */
    uint16_t      opcode;
    uint8_t       n_args;
    uint8_t       arg_types[AI_ARG_MAX];
    uint64_t      required_caps;   /* advisory; kernel is authoritative         */
    uint8_t      implemented;     /* 0 => handler returns a real NOT_IMPLEMENTED */
    uint8_t      out_shape;       /* AI_OUT_*: what a successful result looks like */
    uint16_t      verify_op;       /* the tool that CONFIRMS this one's effect;
                                    * 0 = nothing to verify (this IS an observation) */
    uint32_t      err_mask;        /* AI_ERRBIT(...) of the codes it can return  */
    const char   *summary;         /* published to the model in the tool list   */
    ai_handler_fn handler;
    uint8_t      risk_class;       /* AI_RISK_* mutation / external-effect class */
    uint8_t      requires_confirmation; /* host must obtain operator approval */
    uint32_t     max_bytes;        /* bounded mutation/input ceiling */
    uint32_t     timeout_ms;       /* host-side action result deadline */
} ai_tool_t;

/* The handler every UNIMPLEMENTED entry points at. Public so the dispatcher and
 * tests/kernel/test_ai_tools.c can identify it by pointer: "implemented => not
 * this function" and "not implemented => exactly this function" is the invariant
 * that keeps the table from claiming an ability the OS lacks. It always reports
 * AI_E_NOT_IMPLEMENTED and never touches the OS. */
int ai_h_unimplemented(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_edit(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_patch(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_rollback(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_mkdir(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_append(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_glob(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_grep(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_delete(const ai_arg_t *args, ai_result_t *out);
int ai_h_fs_rename(const ai_arg_t *args, ai_result_t *out);
int ai_h_bin_restore(const ai_arg_t *args, ai_result_t *out);
int ai_h_bin_empty(const ai_arg_t *args, ai_result_t *out);
int ai_h_build_log(const ai_arg_t *args, ai_result_t *out);
int ai_h_diag_capture(const ai_arg_t *args, ai_result_t *out);
int ai_h_diag_parse(const ai_arg_t *args, ai_result_t *out);
int ai_h_static_check(const ai_arg_t *args, ai_result_t *out);
int ai_h_format_run(const ai_arg_t *args, ai_result_t *out);
int ai_h_debug_run(const ai_arg_t *args, ai_result_t *out);
int ai_h_artifact_info(const ai_arg_t *args, ai_result_t *out);
int ai_h_diff_preview(const ai_arg_t *args, ai_result_t *out);
int ai_h_vcs_inspect(const ai_arg_t *args, ai_result_t *out);
int ai_h_proc_terminate(const ai_arg_t *args, ai_result_t *out);
int ai_h_proc_poll(const ai_arg_t *args, ai_result_t *out);

/* The registry. `*n` receives the entry count. */
const ai_tool_t *ai_tools(uint32_t *n);

/* Entry for `opcode`, or 0 if no such tool. */
const ai_tool_t *ai_tool_find(uint16_t opcode);

/* The tool's input schema as a wire-safe string generated from arg_types[]:
 * "path,u64", "path", "-" for none. Published in the TOOLS frame so the model is
 * told the argument shape the validator will actually enforce. Returns the length
 * written (always NUL-terminated). 24 bytes is enough for any legal entry. */
#define AI_ARGSPEC_MAX 24u
uint32_t ai_argspec(const ai_tool_t *t, char *out, uint32_t cap);

/* The rest of the published contract — output shape, failure set, verification
 * tool — packed into one u64 wire argument (ai/schema/sutra_ast_v1.md §3.1). One
 * argument rather than three because widening the frame is a schema decision.
 * The host unpacks with these same shifts; nothing about the contract is
 * hardcoded on that side. */
#define AI_CW_VERIFY_SHIFT   0u
#define AI_CW_VERIFY_MASK    0xFFFFu
#define AI_CW_OUT_SHIFT     16u
#define AI_CW_OUT_MASK       0xFFu
#define AI_CW_ERR_SHIFT     24u
#define AI_CW_ERR_MASK       0xFFFFFFFFu
#define AI_CW_RISK_SHIFT    56u
#define AI_CW_RISK_MASK     0x0Fu
#define AI_CW_CONFIRM_SHIFT 60u
uint64_t ai_contract_word(const ai_tool_t *t);

/* Packed policy metadata for the TOOLS frame. Bits 0-7 are AI_RISK_*, bit 8 is
 * requires_confirmation, bits 16-31 are max_bytes (clamped to 65535), and
 * bits 32-47 are timeout_ms (clamped to 65535). */
#define AI_POLICY_RISK_SHIFT       0u
#define AI_POLICY_RISK_MASK        0xFFu
#define AI_POLICY_CONFIRM_SHIFT    8u
#define AI_POLICY_MAX_SHIFT       16u
#define AI_POLICY_MAX_MASK     0xFFFFu
#define AI_POLICY_TIMEOUT_SHIFT   32u
#define AI_POLICY_TIMEOUT_MASK 0xFFFFu
uint64_t ai_policy_word(const ai_tool_t *t);

/* 1 if `r` is what `t` DECLARED it would be: its error code is AI_E_OK or a
 * member of err_mask, and its output text matches out_shape. 0 means the registry
 * and the implementation disagree — a bug in this OS, not in the model's frame.
 * The service calls this on every real result and fails the session on a
 * mismatch, so a handler cannot return an undeclared error (or a shape the model
 * was told to parse differently) and have it pass for a normal outcome. Pure, so
 * tests/kernel/test_ai_tools.c proves the checker itself. */
int ai_result_contract_ok(const ai_tool_t *t, const ai_result_t *r);

/* Full check of a decoded action: kind, opcode, argument count, argument types,
 * and (advisory) capabilities. Returns AI_REJ_OK and sets *out_tool, else the
 * reason. `have_caps` is the AI service's own capability set. */
int ai_validate_action(const ai_ast_t *ast, uint64_t have_caps,
                       const ai_tool_t **out_tool);

/* Error-code name for logs and error frames. */
const char *ai_err_name(int e);

#endif /* SUTRA_AI_TOOLS_H */
