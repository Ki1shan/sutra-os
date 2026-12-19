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
STUB(ai_h_build_invoke, 13u)
STUB(ai_h_test_run,     14u)
STUB(ai_h_fs_edit,      15u)
STUB(ai_h_fs_patch,     16u)
STUB(ai_h_fs_rollback,  17u)
STUB(ai_h_build_log,    18u)
STUB(ai_h_diag_capture, 19u)
STUB(ai_h_diag_parse,   20u)
STUB(ai_h_static_check, 21u)
STUB(ai_h_format_run,   22u)
STUB(ai_h_debug_run,    23u)
STUB(ai_h_artifact_info,24u)
STUB(ai_h_diff_preview, 25u)
STUB(ai_h_fs_mkdir,     26u)
STUB(ai_h_vcs_inspect,  27u)
STUB(ai_h_proc_terminate, 28u)
STUB(ai_h_fs_append,    29u)
STUB(ai_h_web_fetch,    30u)
STUB(ai_h_fs_glob,      31u)
STUB(ai_h_fs_grep,      32u)
STUB(ai_h_proc_poll,    33u)
STUB(ai_h_fs_delete,    34u)
STUB(ai_h_fs_rename,    35u)
STUB(ai_h_bin_restore,  36u)
STUB(ai_h_bin_empty,    37u)
STUB(ai_h_pkg_discover, 38u)
STUB(ai_h_pkg_install,  39u)
STUB(ai_h_pkg_remove,   40u)
