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
#define AI_OP_SYS_OBSERVE   10u
#define AI_OP_SYS_INSPECT   11u
#define AI_OP_SYS_SCREEN    12u
#define AI_OP_SYS_CONTEXT   13u
#define AI_OP_PROC_SPAWN    20u
#define AI_OP_PROC_WAIT     21u
#define AI_OP_WEB_SEARCH    30u
#define AI_OP_WEB_FETCH     31u
#define AI_OP_WEB_READ      32u
#define AI_OP_PKG_DISCOVER  40u
#define AI_OP_PKG_INSTALL   41u
#define AI_OP_PKG_REMOVE    42u
#define AI_OP_BUILD_INVOKE  50u
#define AI_OP_TEST_RUN      51u
#define AI_OP_PROJ_DETECT   60u
#define AI_OP_PROJ_DEPS     61u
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
    uint8_t       implemented;     /* 0 => handler returns a real NOT_IMPLEMENTED */
    uint8_t       out_shape;       /* AI_OUT_*: what a successful result looks like */
    uint16_t      verify_op;       /* the tool that CONFIRMS this one's effect;
                                    * 0 = nothing to verify (this IS an observation) */
    uint32_t      err_mask;        /* AI_ERRBIT(...) of the codes it can return  */
    const char   *summary;         /* published to the model in the tool list   */
    ai_handler_fn handler;
} ai_tool_t;

/* The handler every UNIMPLEMENTED entry points at. Public so the dispatcher and
 * tests/kernel/test_ai_tools.c can identify it by pointer: "implemented => not
 * this function" and "not implemented => exactly this function" is the invariant
 * that keeps the table from claiming an ability the OS lacks. It always reports
 * AI_E_NOT_IMPLEMENTED and never touches the OS. */
int ai_h_unimplemented(const ai_arg_t *args, ai_result_t *out);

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
uint64_t ai_contract_word(const ai_tool_t *t);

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
