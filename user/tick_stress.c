#include "sutra.h"

int main(void) {
    uint64_t last_ticks = 0;
    int backwards = 0;
    int reads = 0;
    struct proc_stat_rec recs[64];

    /* Poll sys_proc_stat heavily */
    for (int i = 0; i < 100000; i++) {
        int n = sys_proc_stat(recs, sizeof(recs));
        if (n < 0) continue;
        reads++;
        for (int j = 0; j < n; j++) {
            if (recs[j].pid == 1) { // INIT.ELF
                if (recs[j].ticks < last_ticks) {
                    backwards++;
                }
                last_ticks = recs[j].ticks;
            }
        }
    }

    if (backwards > 0) {
        sys_write(1, "TICK STRESS FAIL\n", 17);
        return 1;
    }
    sys_write(1, "TICK STRESS OK\n", 15);
    return 0;
}
