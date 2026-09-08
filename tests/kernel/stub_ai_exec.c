/*
 * tests/kernel/stub_ai_exec.c
 *
 * Host stand-ins for the IMPLEMENTED tool handlers, whose real bodies
 * (user/ai_exec.c) issue syscalls and so cannot run on the host.
 *
 * They have exactly two jobs:
 *   1. Satisfy the linker. "Every registered tool has an implementation" is then
 *      not a claim in a comment — it is a link error the moment it stops holding.
 *   2. Return a per-handler id, so test_ai_tools.c can prove the table's function
 *      pointers really are distinct functions (a copy-pasted row that reuses the
 *      previous row's handler is a silent, plausible bug).
 *
 * They deliberately do NOT emulate the OS: what the real handlers do is proven
 * against the real kernel in tests/integration/v0.8_ai_test.py, not here.
 * ai_h_unimplemented is NOT stubbed — it is pure and lives in user/ai_tools.c, so
 * the "an unimplemented tool never reports success" check tests shipping code.
 */

#include "../../user/ai_tools.h"

#define STUB(fn, id)                                       \
    int fn(const ai_arg_t *a, ai_result_t *r);             \
    int fn(const ai_arg_t *a, ai_result_t *r)              \
    {                                                      \
        (void)a;                                           \
        if (!r) { return AI_E_INVAL; }                     \
        r->err = AI_E_OK; r->n_out = (id); r->out[0] = 0;  \
        return AI_E_OK;                                    \
    }

STUB(ai_h_fs_read,     1u)
STUB(ai_h_fs_write,    2u)
STUB(ai_h_fs_exists,   3u)
STUB(ai_h_sys_observe, 4u)
STUB(ai_h_sys_screen,  5u)
STUB(ai_h_sys_context, 6u)
STUB(ai_h_proc_spawn,  7u)
STUB(ai_h_proc_wait,   8u)
STUB(ai_h_sys_inspect, 9u)
STUB(ai_h_ws_list,    10u)
STUB(ai_h_proj_detect, 11u)
STUB(ai_h_proj_deps,  12u)
