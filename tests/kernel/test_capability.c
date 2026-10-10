/*
 * tests/kernel/test_capability.c
 *
 * v0.8 Phase 5 (capability / policy / audit layer). Host-side, deterministic
 * proof of the PURE authorization logic that the syscall chokepoint
 * (kernel/arch/x86_64/cpu/syscall.c) enforces:
 *
 *   1. SYSCALL -> CAPABILITY MAP. cap_required_for_syscall() returns the correct
 *      capability for every syscall the dispatcher handles, and 0 (always
 *      allowed) for SYS_YIELD/SYS_EXIT and unknown numbers.
 *   2. POLICY. policy_caps_for_path() defaults to least privilege (CAP_BASELINE)
 *      and genuinely VARIES by path (an explicitly-trusted path is elevated) —
 *      i.e. it is a policy, not a constant.
 *   3. ENFORCEMENT PREDICATE. The exact test the dispatcher applies,
 *      (have & need) == need, allows a held capability and denies a missing one,
 *      for baseline, all-caps, and zero-caps subjects.
 *   4. NO PRIVILEGE ESCALATION. Intersecting a path's policy grant with a
 *      baseline parent's caps (what sys_spawn does) never yields authority the
 *      parent lacks — a baseline parent spawning the elevated path does NOT
 *      confer CAP_PROC.
 *
 * The end-to-end enforcement + [audit] emission on the real ring-3 trap path is
 * proven in QEMU by tests/integration/v0.8_cap_test.py. This test pins the pure
 * decision so a regression in the map or policy fails loudly and cheaply.
 *
 * Build/run (added to the Makefile `test` target):
 *   gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o build/test_capability \
 *       tests/kernel/test_capability.c kernel/security/capability.c
 *   build/test_capability
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/security/capability.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { \
        tests_failed++; \
        printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
    } else { \
        printf("PASS: %s\n", msg); \
    } \
} while (0)

/* The exact predicate the dispatcher applies (syscall.c): a syscall is allowed
 * iff the caller holds every bit its required capability names. need==0 (yield/
 * exit/unknown) is therefore always allowed. */
static int allowed(uint64_t caps, uint64_t sysno)
{
    uint64_t need = cap_required_for_syscall(sysno);
    return (caps & need) == need;
}

int main(void)
{
    /* -------- 1. syscall -> capability map (every dispatched number) -------- */
    CHECK(cap_required_for_syscall(1)  == CAP_CONSOLE,  "SYS_WRITE needs CAP_CONSOLE");
    CHECK(cap_required_for_syscall(2)  == CAP_PROC,     "SYS_SPAWN needs CAP_PROC");
    CHECK(cap_required_for_syscall(3)  == CAP_PROC,     "SYS_WAIT needs CAP_PROC");
    CHECK(cap_required_for_syscall(4)  == CAP_FB,       "SYS_MMAP_FB needs CAP_FB");
    CHECK(cap_required_for_syscall(5)  == CAP_FB,       "SYS_GET_FB_INFO needs CAP_FB");
    CHECK(cap_required_for_syscall(52) == CAP_FB,      "SYS_DISPLAY_POLL needs CAP_FB");
    CHECK(cap_required_for_syscall(6)  == CAP_INPUT,    "SYS_READ_EVENT needs CAP_INPUT");
    CHECK(cap_required_for_syscall(7)  == CAP_FB,       "SYS_SHM_CREATE needs CAP_FB");
    CHECK(cap_required_for_syscall(8)  == CAP_FB,       "SYS_SHM_MAP needs CAP_FB");
    CHECK(cap_required_for_syscall(9)  == CAP_IPC,      "SYS_IPC_SEND needs CAP_IPC");
    CHECK(cap_required_for_syscall(10) == CAP_IPC,      "SYS_IPC_RECV needs CAP_IPC");
    CHECK(cap_required_for_syscall(11) == CAP_OBS,      "SYS_OBS_POLL needs CAP_OBS");
    CHECK(cap_required_for_syscall(12) == CAP_FS_READ,  "SYS_FILE_OPEN needs CAP_FS_READ");
    CHECK(cap_required_for_syscall(13) == CAP_FS_READ,  "SYS_FILE_READ needs CAP_FS_READ");
    CHECK(cap_required_for_syscall(14) == CAP_FS_WRITE, "SYS_FILE_WRITE needs CAP_FS_WRITE");
    CHECK(cap_required_for_syscall(15) == CAP_FS_READ,  "SYS_FILE_CLOSE needs CAP_FS_READ");
    CHECK(cap_required_for_syscall(16) == 0,            "SYS_YIELD needs nothing");
    CHECK(cap_required_for_syscall(17) == CAP_AI,       "SYS_AI_SEND needs CAP_AI");
    CHECK(cap_required_for_syscall(18) == CAP_AI,       "SYS_AI_RECV needs CAP_AI");
    /* v0.8 Phase 7 self-knowledge. Both reuse an existing bit deliberately: these
     * assertions are what stop a later "just add CAP_INSPECT" from silently
     * changing what /AI_SVC.ELF (and every baseline program) is allowed to do. */
    CHECK(cap_required_for_syscall(19) == CAP_OBS,      "SYS_PROC_STAT needs CAP_OBS");
    CHECK(cap_required_for_syscall(20) == CAP_FS_READ,  "SYS_DIR_LIST needs CAP_FS_READ");
    CHECK(cap_required_for_syscall(22) == CAP_PROC,     "SYS_PROC_KILL needs CAP_PROC");
    CHECK(cap_required_for_syscall(46) == CAP_FS_WRITE, "SYS_MKDIR needs CAP_FS_WRITE (same as SYS_FILE_WRITE)");
    CHECK(!allowed(CAP_BASELINE, 46), "baseline DENIED SYS_MKDIR (lacks CAP_FS_WRITE)");
    /* Milestone 2: network egress is its own gated authority. All six net syscalls
     * map to CAP_NET, and it is NOT in baseline — the ungated (cap 0) egress hole
     * is closed. A regression back to default:0 fails these loudly. */
    CHECK(cap_required_for_syscall(30) == CAP_NET, "SYS_SOCKET needs CAP_NET");
    CHECK(cap_required_for_syscall(31) == CAP_NET, "SYS_CONNECT needs CAP_NET");
    CHECK(cap_required_for_syscall(32) == CAP_NET, "SYS_SEND needs CAP_NET");
    CHECK(cap_required_for_syscall(33) == CAP_NET, "SYS_RECV needs CAP_NET");
    CHECK(cap_required_for_syscall(34) == CAP_NET, "SYS_DNS_RESOLVE needs CAP_NET");
    CHECK(cap_required_for_syscall(35) == CAP_NET, "SYS_SOCKET_CLOSE needs CAP_NET");
    CHECK((CAP_BASELINE & CAP_NET) == 0, "CAP_NET is NOT in CAP_BASELINE (no egress by default)");
    CHECK(!allowed(CAP_BASELINE, 30), "baseline DENIED SYS_SOCKET (lacks CAP_NET)");
    CHECK(allowed(CAP_ALL, 30) && allowed(CAP_ALL, 35), "CAP_ALL (INIT) may issue net syscalls");
    /* SYS_POWEROFF gating: was ungated (any ring-3 could halt the box). */
    CHECK(cap_required_for_syscall(40) == CAP_POWER, "SYS_POWEROFF needs CAP_POWER");
    CHECK((CAP_BASELINE & CAP_POWER) == 0, "CAP_POWER is NOT in CAP_BASELINE (no halt by default)");
    CHECK(!allowed(CAP_BASELINE, 40), "baseline DENIED SYS_POWEROFF (lacks CAP_POWER)");
    CHECK(allowed(CAP_ALL, 40), "CAP_ALL (INIT) may power off");
    CHECK(!allowed(policy_caps_for_path("/AI_SVC.ELF"), 40),
          "the AI service is DENIED SYS_POWEROFF: the model can never halt the machine");
    CHECK((CAP_BASELINE & CAP_OBS) == CAP_OBS && (CAP_BASELINE & CAP_FS_READ) == CAP_FS_READ,
          "both bits are already in CAP_BASELINE: Phase 5 policy is unchanged");
    CHECK(cap_required_for_syscall(60) == 0,            "SYS_EXIT needs nothing");
    CHECK(cap_required_for_syscall(0)  == 0,            "unknown syscall 0 needs nothing (dispatcher -ENOSYS)");
    CHECK(cap_required_for_syscall(99) == 0,            "unknown syscall 99 needs nothing (dispatcher -ENOSYS)");

    /* -------- 2. policy: least-privilege default, varies by path -------- */
    CHECK(policy_caps_for_path("/CHILD.ELF") == CAP_BASELINE, "unlisted path -> baseline (least privilege)");
    CHECK(policy_caps_for_path(NULL)         == CAP_BASELINE, "NULL path -> baseline (no crash, least privilege)");
    CHECK(policy_caps_for_path("/PRIV.ELF")  == (CAP_BASELINE | CAP_PROC), "trusted path elevated to baseline+PROC");
    CHECK((policy_caps_for_path("/PRIV.ELF") & CAP_PROC) != 0, "trusted path actually holds CAP_PROC");
    CHECK((policy_caps_for_path("/CHILD.ELF") & CAP_PROC) == 0, "baseline path does NOT hold CAP_PROC");

    /* Phase 7: the AI bridge is authority no program gets by accident. Each of
     * these is a security claim about the policy table, not a style preference. */
    CHECK((CAP_BASELINE & CAP_AI) == 0,
          "CAP_AI is NOT in CAP_BASELINE (no program reaches the model by default)");
    CHECK((CAP_ALL & CAP_AI) != 0, "CAP_ALL includes CAP_AI (INIT is trusted)");
    CHECK((policy_caps_for_path("/CHILD.ELF") & CAP_AI) == 0,
          "an ordinary path holds no CAP_AI");
    CHECK((policy_caps_for_path("/PRIV.ELF") & CAP_AI) == 0,
          "the pre-existing trusted path was NOT silently granted CAP_AI");
    CHECK(policy_caps_for_path("/AI_SVC.ELF") ==
          (CAP_BASELINE | CAP_AI | CAP_FS_WRITE | CAP_PROC | CAP_FB | CAP_NET),
          "/AI_SVC.ELF gets exactly the declared AI-service set");
    CHECK((policy_caps_for_path("/AI_SVC.ELF") & ~CAP_ALL) == 0,
          "the AI service's grant claims no bit outside CAP_ALL");
    /*
     * Phase 7 originally had AI_SVC.ELF equal to CAP_ALL. CAP_INPUT carved the
     * keyboard out of its ceiling; CAP_NET was later added to both CAP_ALL and
     * this row (web.fetch). CAP_POWER was then added to CAP_ALL but pointedly NOT
     * to this row, so the identity is now "everything EXCEPT input and power": the
     * AI service can fetch and write, but can neither read raw input nor halt.
     */
    CHECK(policy_caps_for_path("/AI_SVC.ELF") == (CAP_ALL & ~CAP_INPUT & ~CAP_POWER),
          "the AI service's ceiling is CAP_ALL EXCEPT CAP_INPUT and CAP_POWER: fine-grained isolation is real");
    /* The AI service is powerful, not omnipotent: spawned by a baseline parent it
     * gains nothing, because sys_spawn intersects with the parent's own caps. */
    CHECK((policy_caps_for_path("/AI_SVC.ELF") & CAP_BASELINE) == CAP_BASELINE,
          "a baseline parent spawning /AI_SVC.ELF confers only baseline (no CAP_AI)");
    CHECK((policy_caps_for_path("/AI_SVC.ELF") & CAP_BASELINE & CAP_AI) == 0,
          "and specifically not the bridge");

    /* -------- 3. enforcement predicate -------- */
    /* Baseline subject: held caps allowed, missing caps denied. */
    CHECK(allowed(CAP_BASELINE, 1),  "baseline may SYS_WRITE (holds CAP_CONSOLE)");
    CHECK(allowed(CAP_BASELINE, 9),  "baseline may SYS_IPC_SEND (holds CAP_IPC)");
    CHECK(allowed(CAP_BASELINE, 11), "baseline may SYS_OBS_POLL (holds CAP_OBS)");
    CHECK(allowed(CAP_BASELINE, 12), "baseline may SYS_FILE_OPEN (holds CAP_FS_READ)");
    CHECK(allowed(CAP_BASELINE, 16), "baseline may SYS_YIELD (needs nothing)");
    CHECK(allowed(CAP_BASELINE, 60), "baseline may SYS_EXIT (needs nothing)");
    CHECK(!allowed(CAP_BASELINE, 2),  "baseline DENIED SYS_SPAWN (lacks CAP_PROC)");
    CHECK(!allowed(CAP_BASELINE, 3),  "baseline DENIED SYS_WAIT (lacks CAP_PROC)");
    CHECK(!allowed(CAP_BASELINE, 4),  "baseline DENIED SYS_MMAP_FB (lacks CAP_FB)");
    CHECK(!allowed(CAP_BASELINE, 52), "baseline DENIED SYS_DISPLAY_POLL (lacks CAP_FB)");
    CHECK(!allowed(CAP_BASELINE, 14), "baseline DENIED SYS_FILE_WRITE (lacks CAP_FS_WRITE)");
    CHECK(!allowed(CAP_BASELINE, 17), "baseline DENIED SYS_AI_SEND (lacks CAP_AI)");
    CHECK(!allowed(CAP_BASELINE, 18), "baseline DENIED SYS_AI_RECV (lacks CAP_AI)");
    /* Holding the bridge is not holding the actions a model might ask for. */
    CHECK(allowed(CAP_BASELINE | CAP_AI, 17),  "CAP_AI alone is enough for the bridge");
    CHECK(!allowed(CAP_BASELINE | CAP_AI, 14), "but CAP_AI does NOT confer SYS_FILE_WRITE");
    CHECK(!allowed(CAP_BASELINE | CAP_AI, 2),  "and CAP_AI does NOT confer SYS_SPAWN");

    /* All-caps subject (INIT): every dispatched syscall allowed. */
    for (uint64_t s = 1; s <= 18; s++) {
        CHECK(allowed(CAP_ALL, s), "CAP_ALL may issue every syscall 1..18");
    }
    CHECK(allowed(CAP_ALL, 60), "CAP_ALL may SYS_EXIT");

    /* Zero-caps subject: everything that needs a cap is denied; exit/yield still ok. */
    CHECK(!allowed(0, 1),  "zero-caps DENIED SYS_WRITE");
    CHECK(!allowed(0, 9),  "zero-caps DENIED SYS_IPC_SEND");
    CHECK(!allowed(0, 12), "zero-caps DENIED SYS_FILE_OPEN");
    CHECK(!allowed(0, 17), "zero-caps DENIED SYS_AI_SEND");
    CHECK(allowed(0, 16),  "zero-caps may still SYS_YIELD");
    CHECK(allowed(0, 60),  "zero-caps may still SYS_EXIT");

    /* -------- 4. no privilege escalation via spawn (the intersection) -------- */
    /* sys_spawn computes child caps = policy(path) & parent->caps. A BASELINE
     * parent spawning the elevated /PRIV.ELF must NOT confer CAP_PROC, because the
     * parent itself lacks it. */
    uint64_t escalated = policy_caps_for_path("/PRIV.ELF") & CAP_BASELINE;
    CHECK((escalated & CAP_PROC) == 0, "baseline parent spawning /PRIV.ELF does NOT gain CAP_PROC (no escalation)");
    CHECK(escalated == CAP_BASELINE,   "baseline parent's grant is clamped to its own authority");
    /* A CAP_ALL parent spawning /PRIV.ELF DOES confer the elevated set. */
    CHECK((policy_caps_for_path("/PRIV.ELF") & CAP_ALL) == (CAP_BASELINE | CAP_PROC),
          "CAP_ALL parent confers the full policy grant to /PRIV.ELF");

    printf("\n%d checks, %d failed\n", tests_run, tests_failed);
    if (tests_failed == 0) {
        printf("test_capability: ALL PASS\n");
        return 0;
    }
    return 1;
}
