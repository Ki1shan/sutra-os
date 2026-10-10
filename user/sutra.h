#ifndef SUTRA_H
#define SUTRA_H

#include <stdint.h>

// 1. OBSERVATION LAYER
typedef struct {
    uint64_t timestamp;
    uint32_t type;
    uint32_t pid;
    uint64_t data1;
    uint64_t data2;
} obs_event_t;

#define OBS_EV_SYSCALL 1
#define OBS_EV_PROCESS_CREATE 2
#define OBS_EV_PROCESS_EXIT 3
#define OBS_EV_FILE_OPEN 4
/* v0.8 Phase 7: a frame crossed the AI host bridge. data1 = its length in bytes.
 * The CONTENT is deliberately not observable here — the kernel never parsed it
 * (see kernel/drivers/ai_bridge.h), so the event records that a frame moved and
 * how big it was, which is what an audit needs, and nothing it cannot know. */
#define OBS_EV_AI_FRAME_TX 5
#define OBS_EV_AI_FRAME_RX 6
#define OBS_EV_SECURITY_DENIAL 7

int obs_poll(obs_event_t *ev);

// 2. SUTRA VISION
typedef struct {
    int x, y, w, h;
} vision_rect_t;

void vision_init(uint32_t *fb, int w, int h);
int vision_detect_changes(vision_rect_t *out_rects, int max_rects);
void vision_snapshot(void); // saves state for next diff

// 3. CONTEXT ENGINE
typedef struct {
    int active_app_pid;
    char last_error[128];
    char recent_activity[256];
    int recent_syscall_count;
    int recent_file_opens;
} sutra_context_t;

void ctx_init(void);
void ctx_push_observation(const obs_event_t *ev);
void ctx_push_vision(const vision_rect_t *rects, int num_rects);
void ctx_get_summary(sutra_context_t *out_ctx);

// 4. OS / TOOL LAYER
int tool_exec(const char *path); // returns PID
int tool_wait(int pid, int *status);
int tool_read_file(const char *path, char *buf, uint32_t max_len);
int tool_write_file(const char *path, const char *buf, uint32_t len);

static inline void sys_poweroff(void) {
    __asm__ volatile("int $0x80" : : "a"(40));
}

#endif
